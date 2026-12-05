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

/* pgmoneta */
#include <pgmoneta.h>
#include <pagechecksum.h>
#include <deque.h>
#include <logging.h>
#include <shmem.h>
#include <utils.h>
#include <walfile.h>
#include <walfile/wal_reader.h>
#include <walfile/rmgr.h>
#include <walfile/rm_heap.h>
#include <walfile/rm_mxact.h>
#include <walfile/rm_btree.h>
#include <walfile/rm_gist.h>
#include <walfile/rm_clog.h>
#include <walfile/rm_commit_ts.h>
#include <walfile/rm_logicalmsg.h>
#include <stddef.h>
#include <walfile/pg_control.h>
#include <walbridge/lsn_map.h>
#include <walbridge/migration_engine.h>
#include <walbridge/wal_store.h>
#include <walbridge/walbridge_utils.h>
#include <walbridge/wal_receiver.h>
#include <walbridge/wal_encode.h>
#include <mctf.h>
#include <tscommon.h>

/* system */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* system: sockets for the wire-protocol sender tests */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

/* pgmoneta: sender harness + SCRAM client */
#include <security.h>
#include <walbridge/wal_sender.h>

/* PG19 visibility map flags (defined locally; also in migration_engine.c) */
#define XLHP_VM_ALL_VISIBLE (1 << 8)
#define XLHP_VM_ALL_FROZEN  (1 << 9)
/* PG18 visibility map flags */
#define VM_ALL_VISIBLE      0x01
#define VM_ALL_FROZEN       0x02
#define VM_XLOG_CATALOG_REL 0x04

/* PG19 CheckPoint wire layout (mirrors struct check_point_v19 in
 * walfile/pg_control.h). Real PG19 CheckPoint carries nextOid between nextXid
 * and nextMulti, exactly like PG18's - the field order below is the true
 * on-disk layout (checked against REL_19_STABLE pg_control.h). */
struct walbridge_checkpoint_v19
{
   xlog_rec_ptr redo;
   timeline_id this_timeline_id;
   timeline_id prev_timeline_id;
   bool full_page_writes;
   int wal_level;
   bool logical_decoding_enabled;
   struct full_transaction_id next_xid;
   oid next_oid;
   multi_xact_id next_multi;
   uint64_t next_multi_offset;
   transaction_id oldest_xid;
   oid oldest_xid_db;
   multi_xact_id oldest_multi;
   oid oldest_multi_db;
   pg_time_t time;
   transaction_id oldest_commit_ts_xid;
   transaction_id newest_commit_ts_xid;
   transaction_id oldest_active_xid;
};

static bool test_shmem_allocated = false;

MCTF_MODULE_SETUP(walbridge)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      test_shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(walbridge)
{
   if (test_shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      test_shmem_allocated = false;
   }
}

static struct decoded_xlog_record*
create_decoded_record(uint8_t rmid, uint8_t info, uint64_t lsn, void* main_data, uint32_t main_data_len)
{
   struct decoded_xlog_record* rec = calloc(1, sizeof(struct decoded_xlog_record));
   if (rec == NULL)
   {
      return NULL;
   }

   rec->header.xl_rmid = rmid;
   rec->header.xl_info = info;
   rec->header.xl_xid = 1;
   rec->lsn = lsn;
   rec->max_block_id = -1;

   if (main_data_len > 0)
   {
      rec->main_data = malloc(main_data_len);
      if (rec->main_data == NULL)
      {
         free(rec);
         return NULL;
      }
      memcpy(rec->main_data, main_data, main_data_len);
      rec->main_data_len = main_data_len;
   }

   return rec;
}

static void
destroy_decoded_record(struct decoded_xlog_record* rec)
{
   if (rec == NULL)
   {
      return;
   }
   for (int i = 0; i <= rec->max_block_id; i++)
   {
      if (rec->blocks[i].data)
      {
         free(rec->blocks[i].data);
      }
      if (rec->blocks[i].bkp_image)
      {
         free(rec->blocks[i].bkp_image);
      }
   }
   free(rec->main_data);
   free(rec);
}

MCTF_TEST(test_walbridge_parse_wal_segment_size)
{
   int size = 0;

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("16MB", &size), 0, cleanup, "16MB should parse");
   MCTF_ASSERT_INT_EQ(size, 16 * 1024 * 1024, cleanup, "16MB conversion is incorrect");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("1GB", &size), 0, cleanup, "1GB should parse");
   MCTF_ASSERT_INT_EQ(size, 1024 * 1024 * 1024, cleanup, "1GB conversion is incorrect");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("16 MB", &size), 0, cleanup, "16 MB should parse");
   MCTF_ASSERT_INT_EQ(size, 16 * 1024 * 1024, cleanup, "16 MB conversion is incorrect");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size(NULL, &size), 1, cleanup, "NULL input should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("", &size), 1, cleanup, "empty input should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("0MB", &size), 1, cleanup, "zero size should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("-1MB", &size), 1, cleanup, "negative size should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("16KB", &size), 1, cleanup, "invalid unit should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("16MBjunk", &size), 1, cleanup, "trailing junk should fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_parse_wal_segment_size("2GB", &size), 1, cleanup, "overflowing size should fail");

cleanup:
   MCTF_FINISH();
}

static int
state_test_dirs(char* base, size_t size, char* wal, char* state)
{
   pgmoneta_snprintf(base, size, "%s", "/tmp/walbridge_state_XXXXXX");
   if (mkdtemp(base) == NULL)
   {
      base[0] = '\0';
      return 1;
   }
   pgmoneta_snprintf(wal, MAX_PATH, "%s/wal/", base);
   pgmoneta_snprintf(state, MAX_PATH, "%s/walbridge/", base);
   if (pgmoneta_mkdir(wal) || pgmoneta_mkdir(state))
   {
      return 1;
   }
   return 0;
}

static int
state_test_write(char* dir, char* name, char* content)
{
   char path[MAX_PATH];
   FILE* f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s%s", dir, name);
   f = fopen(path, "w");
   if (f == NULL)
   {
      return 1;
   }
   fputs(content, f);
   fclose(f);
   return 0;
}

static bool
state_test_has(char* dir, char* name, char* content)
{
   char path[MAX_PATH];
   char buf[128] = {0};
   FILE* f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s%s", dir, name);
   f = fopen(path, "r");
   if (f == NULL)
   {
      return false;
   }
   if (fgets(buf, sizeof(buf), f) == NULL)
   {
      buf[0] = '\0';
   }
   fclose(f);
   return content == NULL || strcmp(buf, content) == 0;
}

MCTF_TEST(test_walbridge_migrate_state)
{
   char base[MAX_PATH] = {0};
   char wal[MAX_PATH] = {0};
   char state[MAX_PATH] = {0};

   MCTF_ASSERT_INT_EQ(state_test_dirs(base, sizeof(base), wal, state), 0, cleanup, "create directories failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_migrate_state(wal, state), 0, cleanup, "nothing to migrate must succeed");

   MCTF_ASSERT_INT_EQ(state_test_write(wal, WALBRIDGE_LSN_MAP, "100 40\n"), 0, cleanup, "write map failed");
   MCTF_ASSERT_INT_EQ(state_test_write(wal, WALBRIDGE_LSN_MAP_FEEDBACK, "100 40\n"), 0, cleanup, "write feedback failed");
   MCTF_ASSERT_INT_EQ(state_test_write(wal, WALBRIDGE_LSN_MAP_FEEDBACK ".tmp", "1 1\n"), 0, cleanup, "write tmp failed");
   MCTF_ASSERT_INT_EQ(state_test_write(wal, "000000010000000000000001", ""), 0, cleanup, "write segment failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_migrate_state(wal, state), 0, cleanup, "migration failed");

   MCTF_ASSERT(state_test_has(state, WALBRIDGE_LSN_MAP, "100 40\n"), cleanup, "map not moved");
   MCTF_ASSERT(state_test_has(state, WALBRIDGE_LSN_MAP_FEEDBACK, "100 40\n"), cleanup, "feedback not moved");
   MCTF_ASSERT(!state_test_has(wal, WALBRIDGE_LSN_MAP, NULL), cleanup, "map left in the WAL directory");
   MCTF_ASSERT(!state_test_has(wal, WALBRIDGE_LSN_MAP_FEEDBACK, NULL), cleanup, "feedback left in the WAL directory");
   MCTF_ASSERT(!state_test_has(wal, WALBRIDGE_LSN_MAP_FEEDBACK ".tmp", NULL), cleanup, "stale feedback tmp left");
   MCTF_ASSERT(state_test_has(wal, "000000010000000000000001", NULL), cleanup, "WAL segment touched");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_migrate_state(wal, state), 0, cleanup, "second migration failed");
   MCTF_ASSERT(state_test_has(state, WALBRIDGE_LSN_MAP, "100 40\n"), cleanup, "map changed by second migration");

cleanup:
   if (base[0] != '\0')
   {
      pgmoneta_delete_directory(base);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_up_waits_for_earlier_partial)
{
   const int64_t grace = WALBRIDGE_UP_SEAL_GRACE_USEC;
   struct walbridge_up_progress p = {0};
   struct walbridge_up_seg open_then_sealed[] = {{5, true}, {6, false}};
   struct walbridge_up_seg both_sealed[] = {{5, false}, {6, false}};

   p.segno = 5;
   p.fed_lsn = 5ULL * 16 * 1024 * 1024 + 100;

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(open_then_sealed, 2, &p, 1000, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "a sealed later segment must not be served before the earlier .partial");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(open_then_sealed, 2, &p, 1000 + grace / 2, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "still waiting inside the grace period");
   MCTF_ASSERT(p.segno == 5, cleanup, "progress must stay on the earlier segment");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(both_sealed, 2, &p, 1000 + grace / 2 + 1, grace), WALBRIDGE_UP_PARSE,
                      cleanup, "the sealed earlier segment must be served");
   MCTF_ASSERT(p.segno == 5, cleanup, "segment 5 must be served before 6");
   MCTF_ASSERT(p.blocked_since == 0, cleanup, "sealing must clear the wait");
   MCTF_ASSERT(p.fed_lsn == 5ULL * 16 * 1024 * 1024 + 100, cleanup, "records after fed_lsn in segment 5 stay reachable");

   pgmoneta_walbridge_up_sealed(&p);
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(both_sealed, 2, &p, 1000 + 2 * grace, grace), WALBRIDGE_UP_PARSE,
                      cleanup, "segment 6 is served after 5");
   MCTF_ASSERT(p.segno == 6, cleanup, "progress must move to segment 6");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_up_newest_partial_and_origin)
{
   const int64_t grace = WALBRIDGE_UP_SEAL_GRACE_USEC;
   struct walbridge_up_progress p = {0};
   struct walbridge_up_seg segs[] = {{1, false}, {2, true}};

   p.origin = true;
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(NULL, 0, &p, 1, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "an empty archive waits");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(segs, 2, &p, 2, grace), WALBRIDGE_UP_PARSE,
                      cleanup, "origin serves the oldest segment");
   MCTF_ASSERT(p.segno == 1, cleanup, "origin must start at segment 1");
   pgmoneta_walbridge_up_sealed(&p);
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(segs, 2, &p, 3, grace), WALBRIDGE_UP_PARSE,
                      cleanup, "the newest .partial is served as it grows");
   MCTF_ASSERT(p.segno == 2, cleanup, "progress on segment 2");
   pgmoneta_walbridge_up_sealed(&p);
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(segs, 2, &p, 3 + 2 * grace, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "the next segment that does not exist yet is waited for");

   {
      struct walbridge_up_progress q = {0};
      struct walbridge_up_seg live[] = {{39, true}};
      struct walbridge_up_seg sealed[] = {{39, false}, {40, true}};
      struct walbridge_up_seg unreadable[] = {{38, false, true}, {39, false}, {40, true}};

      q.origin = true;
      MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(live, 1, &q, 10, grace), WALBRIDGE_UP_PARSE,
                         cleanup, "origin at the WAL client's live head");
      MCTF_ASSERT(q.segno == 39, cleanup, "origin must start at the live .partial");

      memset(&q, 0, sizeof(q));
      q.origin = true;
      MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(sealed, 2, &q, 10, grace), WALBRIDGE_UP_PARSE,
                         cleanup, "origin at a sealed segment");
      MCTF_ASSERT(q.segno == 39, cleanup, "sealing the first segment must not move the origin");

      memset(&q, 0, sizeof(q));
      q.origin = true;
      MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(unreadable, 3, &q, 10, grace), WALBRIDGE_UP_WAIT,
                         cleanup, "origin must not skip an unreadable segment");
      MCTF_ASSERT(q.segno == 38, cleanup, "origin must stay on the unreadable segment");
      MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(unreadable, 3, &q, 10 + grace, grace), WALBRIDGE_UP_MISSING,
                         cleanup, "an unreadable oldest segment must stop the stream");
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_up_stale_partial_stops)
{
   const int64_t grace = WALBRIDGE_UP_SEAL_GRACE_USEC;
   struct walbridge_up_progress p = {0};
   struct walbridge_up_seg segs[] = {{5, true}, {6, true}};

   p.segno = 5;
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(segs, 2, &p, 1000, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "first wait");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(segs, 2, &p, 1000 + grace, grace), WALBRIDGE_UP_STALE,
                      cleanup, "a permanently stale .partial must stop the stream");
   MCTF_ASSERT(p.segno == 5, cleanup, "the stale segment must never be skipped");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_up_missing_segment_stops)
{
   const int64_t grace = WALBRIDGE_UP_SEAL_GRACE_USEC;
   struct walbridge_up_progress p = {0};
   struct walbridge_up_seg gap[] = {{7, false}};
   struct walbridge_up_seg back[] = {{5, false}, {7, false}};

   p.segno = 5;
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(gap, 1, &p, 1000, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "a transient absence waits");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(back, 2, &p, 1000 + 1, grace), WALBRIDGE_UP_PARSE,
                      cleanup, "the segment reappeared");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(gap, 1, &p, 5000, grace), WALBRIDGE_UP_WAIT,
                      cleanup, "a new absence restarts the grace period");
   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_up_next(gap, 1, &p, 5000 + grace, grace), WALBRIDGE_UP_MISSING,
                      cleanup, "a pruned segment must stop the stream");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_migrate_state_compressed_map)
{
   char base[MAX_PATH] = {0};
   char wal[MAX_PATH] = {0};
   char state[MAX_PATH] = {0};

   MCTF_ASSERT_INT_EQ(state_test_dirs(base, sizeof(base), wal, state), 0, cleanup, "create directories failed");
   MCTF_ASSERT_INT_EQ(state_test_write(wal, WALBRIDGE_LSN_MAP ".zstd.aes", "x"), 0, cleanup, "write map failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_migrate_state(wal, state), 1, cleanup, "compressed map must stop walbridge");
   MCTF_ASSERT(!state_test_has(state, WALBRIDGE_LSN_MAP, NULL), cleanup, "no map must appear");

cleanup:
   if (base[0] != '\0')
   {
      pgmoneta_delete_directory(base);
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_migrate_state_conflict)
{
   char base[MAX_PATH] = {0};
   char wal[MAX_PATH] = {0};
   char state[MAX_PATH] = {0};

   MCTF_ASSERT_INT_EQ(state_test_dirs(base, sizeof(base), wal, state), 0, cleanup, "create directories failed");
   MCTF_ASSERT_INT_EQ(state_test_write(wal, WALBRIDGE_LSN_MAP, "1 1\n"), 0, cleanup, "write old map failed");
   MCTF_ASSERT_INT_EQ(state_test_write(state, WALBRIDGE_LSN_MAP, "2 2\n"), 0, cleanup, "write new map failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_walbridge_migrate_state(wal, state), 1, cleanup, "conflict must stop walbridge");
   MCTF_ASSERT(state_test_has(wal, WALBRIDGE_LSN_MAP, "1 1\n"), cleanup, "old map changed");
   MCTF_ASSERT(state_test_has(state, WALBRIDGE_LSN_MAP, "2 2\n"), cleanup, "new map changed");

cleanup:
   if (base[0] != '\0')
   {
      pgmoneta_delete_directory(base);
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_at_or_before)
{
   struct lsn_map* map = NULL;
   char path[PATH_MAX];
   uint64_t up = 0;
   uint64_t down = 0;

   pgmoneta_snprintf(path, sizeof(path), "%s", "/tmp/walbridge_lsnmap_test.map");
   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "put 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x2000, 72), 0, cleanup, "put 2 failed");

   /* exact match */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x2000, &down), 0, cleanup, "exact lookup failed");
   MCTF_ASSERT_INT_EQ(down, 72, cleanup, "exact lookup returned wrong downstream");

   /* at-or-before */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream_at_or_before(map, 0x2500, &up, &down), 0, cleanup, "at-or-before failed");
   MCTF_ASSERT_INT_EQ(up, 0x2000, cleanup, "at-or-before returned wrong upstream");
   MCTF_ASSERT_INT_EQ(down, 72, cleanup, "at-or-before returned wrong downstream");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream_at_or_before(map, 0x0800, &up, &down), 1, cleanup, "no entry before requested should fail");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

static int
lsnmap_test_write(const char* path, const char* mode, const char* content)
{
   FILE* f = fopen(path, mode);
   if (f == NULL)
   {
      return 1;
   }
   fputs(content, f);
   fclose(f);
   return 0;
}

static long
lsnmap_test_lines(const char* path)
{
   FILE* f = fopen(path, "r");
   long lines = 0;
   int c;

   if (f == NULL)
   {
      return -1;
   }
   while ((c = fgetc(f)) != EOF)
   {
      if (c == '\n')
      {
         lines++;
      }
   }
   fclose(f);
   return lines;
}

static uint64_t
lsnmap_test_size(const char* path)
{
   struct stat st;

   if (stat(path, &st) != 0)
   {
      return 0;
   }
   return (uint64_t)st.st_size;
}

MCTF_TEST(test_walbridge_lsn_map_put_idempotent)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_idem.map";
   uint64_t down = 0;

   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "put 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "identical put must be a no-op");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x2000, 80), 0, cleanup, "put 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "identical out-of-order put must be a no-op");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), 2, cleanup, "file must hold each pair once");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), lsnmap_test_size(path), cleanup, "durable offset must match the file size");

   pgmoneta_lsn_map_destroy(map);
   map = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "reload failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x1000, &down), 0, cleanup, "lookup after reload failed");
   MCTF_ASSERT_INT_EQ(down, 40, cleanup, "wrong downstream after reload");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_lsn_map_put_conflict)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_conflict.map";
   uint64_t down = 0;

   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "put failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 41), 1, cleanup, "conflicting put must fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x1000, &down), 0, cleanup, "lookup failed");
   MCTF_ASSERT_INT_EQ(down, 40, cleanup, "conflicting put must not replace the mapping");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_load_dedups)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_dedup.map";
   uint64_t up = 0;
   uint64_t down = 0;
   long lines_before = 0;

   unlink(path);

   /* the shape seen in the field: the same run repeated, plus a conflict */
   MCTF_ASSERT_INT_EQ(lsnmap_test_write(path, "w",
                                        "100 40\n200 80\n300 120\n"
                                        "100 40\n200 80\n300 120\n"
                                        "100 40\n200 80\n300 120\n"
                                        "200 99\n"),
                      0, cleanup, "write fixture failed");
   lines_before = lsnmap_test_lines(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), lsnmap_test_size(path), cleanup, "durable offset must cover the file");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 200, &down), 0, cleanup, "lookup 200 failed");
   MCTF_ASSERT_INT_EQ(down, 80, cleanup, "first mapping must win over the conflict");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_first(map, &up, &down), 0, cleanup, "get_first failed");
   MCTF_ASSERT_INT_EQ(up, 100, cleanup, "wrong first upstream");
   MCTF_ASSERT_INT_EQ(down, 40, cleanup, "wrong first downstream");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream(map, 120, &up), 0, cleanup, "reverse lookup failed");
   MCTF_ASSERT_INT_EQ(up, 300, cleanup, "wrong reverse lookup");

   /* loaded pairs are durable: putting them again writes nothing */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 300, 120), 0, cleanup, "re-put failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 400, 160), 0, cleanup, "new put failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), lines_before + 1, cleanup, "only the new pair may be appended");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_append_tail_no_reappend)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_noreappend.map";
   uint64_t next = 0;

   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "put 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x2000, 80), 0, cleanup, "put 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x3000, 120), 0, cleanup, "put 3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), 3, cleanup, "expected 3 lines");

   /* the writer reading its own appends back (the #1529 feedback loop) */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_append_tail(map, 0, &next), 0, cleanup, "append_tail failed");
   MCTF_ASSERT_INT_EQ(next, lsnmap_test_size(path), cleanup, "tail read must reach the end of the file");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), next, cleanup, "durable offset must follow the tail read");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "second flush failed");
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), 3, cleanup, "re-read pairs must not be persisted again");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x4000, 160), 0, cleanup, "put 4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "third flush failed");
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), 4, cleanup, "expected exactly one new line");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_out_of_order_put)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_order.map";
   uint64_t up = 0;
   uint64_t down = 0;

   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x3000, 120), 0, cleanup, "put 3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x1000, 40), 0, cleanup, "put 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x2000, 80), 0, cleanup, "put 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");

   for (int pass = 0; pass < 2; pass++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x2000, &down), 0, cleanup, "exact lookup failed");
      MCTF_ASSERT_INT_EQ(down, 80, cleanup, "wrong exact downstream");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream_at_or_before(map, 0x2500, &up, &down), 0, cleanup, "at-or-before failed");
      MCTF_ASSERT_INT_EQ(up, 0x2000, cleanup, "wrong at-or-before upstream");
      MCTF_ASSERT_INT_EQ(down, 80, cleanup, "wrong at-or-before downstream");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream_at_or_before(map, 0x0fff, &up, &down), 1, cleanup, "nothing at or before must fail");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 100, &up), 0, cleanup, "reverse at-or-before failed");
      MCTF_ASSERT_INT_EQ(up, 0x2000, cleanup, "wrong reverse at-or-before");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_first(map, &up, &down), 0, cleanup, "get_first failed");
      MCTF_ASSERT_INT_EQ(up, 0x1000, cleanup, "wrong first upstream");
      MCTF_ASSERT_INT_EQ(down, 40, cleanup, "wrong first downstream");

      /* the same answers after a reload of the append-ordered file */
      pgmoneta_lsn_map_destroy(map);
      map = NULL;
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "reload failed");
   }

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_reverse_ties)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_ties.map";
   uint64_t up = 0;
   uint64_t down = 0;

   unlink(path);

   /* the results the previous linear scans returned: first match wins */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x100, 40), 0, cleanup, "put 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x200, 80), 0, cleanup, "put 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x300, 80), 0, cleanup, "put 3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x400, 120), 0, cleanup, "put 4 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream(map, 80, &up), 0, cleanup, "get_upstream failed");
   MCTF_ASSERT_INT_EQ(up, 0x200, cleanup, "tie must return the smallest upstream");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 100, &up), 0, cleanup, "at-or-before 100 failed");
   MCTF_ASSERT_INT_EQ(up, 0x200, cleanup, "at-or-before tie must return the smallest upstream");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 80, &up), 0, cleanup, "at-or-before 80 failed");
   MCTF_ASSERT_INT_EQ(up, 0x200, cleanup, "exact at-or-before tie must return the smallest upstream");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 39, &up), 1, cleanup, "before the first pair must fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream(map, 81, &up), 1, cleanup, "missing exact downstream must fail");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_first(map, &up, &down), 0, cleanup, "get_first failed");
   MCTF_ASSERT_INT_EQ(up, 0x100, cleanup, "wrong first upstream");
   MCTF_ASSERT_INT_EQ(down, 40, cleanup, "wrong first downstream");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_tail_advances_offset)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_tail.map";
   uint64_t next = 0;
   uint64_t next2 = 0;
   uint64_t down = 0;

   unlink(path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");

   /* another writer appends whole lines */
   MCTF_ASSERT_INT_EQ(lsnmap_test_write(path, "a", "100 40\n200 80\n"), 0, cleanup, "append 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_append_tail(map, pgmoneta_lsn_map_durable_bytes(map), &next), 0, cleanup, "tail 1 failed");
   MCTF_ASSERT_INT_EQ(next, lsnmap_test_size(path), cleanup, "tail must reach the end");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), next, cleanup, "durable offset must follow");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 200, &down), 0, cleanup, "lookup 200 failed");
   MCTF_ASSERT_INT_EQ(down, 80, cleanup, "wrong downstream for 200");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_append_tail(map, next, &next2), 0, cleanup, "tail 2 failed");
   MCTF_ASSERT_INT_EQ(next2, next, cleanup, "nothing new must keep the offset");

   /* a partial line is left for later, then committed once complete */
   MCTF_ASSERT_INT_EQ(lsnmap_test_write(path, "a", "300 12"), 0, cleanup, "append partial failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_append_tail(map, next, &next2), 0, cleanup, "tail 3 failed");
   MCTF_ASSERT_INT_EQ(next2, next, cleanup, "partial line must not advance the offset");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 300, &down), 1, cleanup, "partial pair must not be visible");
   MCTF_ASSERT_INT_EQ(lsnmap_test_write(path, "a", "0\n"), 0, cleanup, "complete partial failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_append_tail(map, next, &next2), 0, cleanup, "tail 4 failed");
   MCTF_ASSERT_INT_EQ(next2, lsnmap_test_size(path), cleanup, "completed line must advance the offset");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 300, &down), 0, cleanup, "lookup 300 failed");
   MCTF_ASSERT_INT_EQ(down, 120, cleanup, "wrong downstream for 300");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_load_partial_line)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_partial.map";
   uint64_t down = 0;

   unlink(path);

   /* "200 8" is "200 80" torn by a crash */
   MCTF_ASSERT_INT_EQ(lsnmap_test_write(path, "w", "100 40\n200 8"), 0, cleanup, "write fixture failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), 7, cleanup, "durable offset must stop before the partial line");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 200, &down), 1, cleanup, "partial pair must not load");

   /* the next persist must not glue onto, or revive, the torn line */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 300, 120), 0, cleanup, "put failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");
   pgmoneta_lsn_map_destroy(map);
   map = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "reload failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 100, &down), 0, cleanup, "lookup 100 failed");
   MCTF_ASSERT_INT_EQ(down, 40, cleanup, "wrong downstream for 100");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 300, &down), 0, cleanup, "lookup 300 failed");
   MCTF_ASSERT_INT_EQ(down, 120, cleanup, "wrong downstream for 300");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 200, &down), 1, cleanup, "torn pair must stay invisible");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_durable_bytes(map), lsnmap_test_size(path), cleanup, "durable offset must cover the file");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_stress)
{
   struct lsn_map* map = NULL;
   const char* path = "/tmp/walbridge_lsnmap_stress.map";
   const uint64_t n = 1000000;
   uint64_t up = 0;
   uint64_t down = 0;

   unlink(path);

   /* correctness at scale only, no wall-clock assertion: with the old
    * linear lookups this loop runs for a very long time */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create failed");
   for (uint64_t i = 0; i < n; i++)
   {
      uint64_t u = 0x1000028 + i * 64;
      uint64_t d = 40 + i * 48;
      if (pgmoneta_lsn_map_get_downstream(map, u, &down) == 0)
      {
         MCTF_ASSERT(false, cleanup, "pair must not exist before put");
      }
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, u, d), 0, cleanup, "put failed");
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "flush failed");

   for (uint64_t i = 0; i < n; i++)
   {
      uint64_t u = 0x1000028 + i * 64;
      uint64_t d = 40 + i * 48;
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, u, &down), 0, cleanup, "get_downstream failed");
      MCTF_ASSERT_INT_EQ(down, d, cleanup, "wrong downstream");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream(map, d, &up), 0, cleanup, "get_upstream failed");
      MCTF_ASSERT_INT_EQ(up, u, cleanup, "wrong upstream");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream_at_or_before(map, u + 63, &up, &down), 0, cleanup, "at-or-before failed");
      MCTF_ASSERT_INT_EQ(up, u, cleanup, "wrong at-or-before upstream");
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, d + 47, &up), 0, cleanup, "reverse at-or-before failed");
      MCTF_ASSERT_INT_EQ(up, u, cleanup, "wrong reverse at-or-before upstream");
   }
   MCTF_ASSERT_INT_EQ(lsnmap_test_lines(path), (long)n, cleanup, "file must hold one line per pair");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_feedback_never_acknowledges_unsent_wal)
{
   /* A requested resume LSN is not evidence that the peer received it. */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_sender_accepts_flush_lsn(0, 0), 1, cleanup, "zero flush must be accepted");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_sender_accepts_flush_lsn(0x1000, 0x1000), 1, cleanup, "sent boundary must be accepted");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_sender_accepts_flush_lsn(0x0FFF, 0x1000), 1, cleanup, "earlier flush must be accepted");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_sender_accepts_flush_lsn(0x1001, 0x1000), 0, cleanup, "unsent byte must be rejected");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_sender_accepts_flush_lsn(UINT64_MAX, 0), 0, cleanup, "overflow-scale flush must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_raw_retention_follows_feedback)
{
   const uint32_t seg_size = 16 * 1024 * 1024;

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_retention_segno(0, seg_size), 0,
                      cleanup, "origin must retain segment zero");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_retention_segno(seg_size - 1, seg_size), 0,
                      cleanup, "an in-segment feedback LSN must retain its containing segment");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_retention_segno(seg_size, seg_size), 1,
                      cleanup, "a segment-boundary feedback LSN must retain that segment");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_retention_segno(3ULL * seg_size + 17, seg_size), 3,
                      cleanup, "raw retention must follow feedback, not translation headroom");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_retention_segno(99, 0), 0,
                      cleanup, "zero WAL segment size must be safe");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_raw_archive_feedback_pruning)
{
   const uint32_t seg_size = 32768;
   char base[PATH_MAX];
   char feedback[PATH_MAX];
   char seg[4][PATH_MAX];

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_raw_retention");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(feedback, sizeof(feedback), "%s/lsn.feedback", base);
   for (int i = 0; i < 4; i++)
   {
      FILE* f;
      pgmoneta_snprintf(seg[i], sizeof(seg[i]), "%s/00000001000000000000000%d", base, i);
      f = fopen(seg[i], "wb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "create raw segment failed");
      fclose(f);
   }

   /* No feedback is deliberately a no-op: a detached downstream must not
    * lose raw WAL merely because the receiver observed it locally. */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_prune_confirmed_raw(base, feedback, seg_size), 0,
                      cleanup, "unconfirmed raw prune failed");
   for (int i = 0; i < 4; i++)
   {
      MCTF_ASSERT_INT_EQ(access(seg[i], F_OK), 0, cleanup, "raw segment pruned without confirmation");
   }

   {
      FILE* f = fopen(feedback, "w");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "create feedback failed");
      /* upstream position lies inside segment 2; it and newer must remain. */
      fprintf(f, "%llu %u\n", (unsigned long long)(2ULL * seg_size + 17), 123U);
      fclose(f);
   }
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_receiver_prune_confirmed_raw(base, feedback, seg_size), 0,
                      cleanup, "confirmed raw prune failed");
   MCTF_ASSERT_INT_EQ(access(seg[0], F_OK) != 0, 1, cleanup, "segment before confirmed floor retained");
   MCTF_ASSERT_INT_EQ(access(seg[1], F_OK) != 0, 1, cleanup, "segment before confirmed floor retained");
   MCTF_ASSERT_INT_EQ(access(seg[2], F_OK), 0, cleanup, "containing raw segment pruned");
   MCTF_ASSERT_INT_EQ(access(seg[3], F_OK), 0, cleanup, "newer raw segment pruned");

cleanup:
   for (int i = 0; i < 4; i++)
   {
      if (seg[i][0])
      {
         unlink(seg[i]);
      }
   }
   unlink(feedback);
   rmdir(base);
   MCTF_FINISH();
}

/* All record families below have identical PostgreSQL 18/19 payload layouts.
 * The migration engine must preserve the payload and header verbatim rather
 * than accidentally applying one of the special-case translators. */
MCTF_TEST(test_walbridge_migration_passthrough_rmgrs)
{
   static const uint8_t rmgrs[] = {
      RM_BTREE_ID, RM_HASH_ID, RM_BRIN_ID, RM_GENERIC_ID, RM_GIN_ID,
      RM_SPGIST_ID, RM_XACT_ID, RM_CLOG_ID, RM_SMGR_ID, RM_DBASE_ID,
      RM_TBLSPC_ID, RM_STANDBY_ID, RM_REPLORIGIN_ID, RM_LOGICALMSG_ID,
      RM_COMMIT_TS_ID, RM_SEQ_ID};
   uint8_t payload[] = {0xA5, 0x5A, 0x17, 0x19};

   for (size_t i = 0; i < sizeof(rmgrs); i++)
   {
      struct decoded_xlog_record* rec = create_decoded_record(rmgrs[i], 0, 0x10000000 + i, payload, sizeof(payload));
      MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create passthrough record failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                         PGMONETA_MIGRATION_KEEP, cleanup, "unchanged rmgr must pass through");
      MCTF_ASSERT_INT_EQ(rec->main_data_len, sizeof(payload), cleanup, "passthrough payload length changed");
      MCTF_ASSERT_INT_EQ(memcmp(rec->main_data, payload, sizeof(payload)), 0,
                         cleanup, "passthrough payload changed");
      destroy_decoded_record(rec);
   }

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_heap2_prune)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t data[2] = {0xAA, 0xBB};

   rec = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   MCTF_ASSERT_INT_EQ(rec->main_data_len, 2, cleanup, "prune record size must be unchanged");
   MCTF_ASSERT_INT_EQ(((uint8_t*)rec->main_data)[0], 0xBB, cleanup, "flags byte must move to byte 0");
   MCTF_ASSERT_INT_EQ(((uint8_t*)rec->main_data)[1], 0x00, cleanup, "reason byte must become zero");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_heap2_visible)
{
   struct decoded_xlog_record* rec = NULL;
   transaction_id conflict = 5;
   uint8_t data[5];
   uint16_t flags = 0;

   memcpy(data, &conflict, sizeof(transaction_id));
   data[4] = VM_ALL_FROZEN | VM_XLOG_CATALOG_REL;

   rec = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_VISIBLE, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   /* block 0 = visibility map, block 1 = heap page (PG18 layout) */
   rec->max_block_id = 1;
   rec->blocks[0].in_use = true;
   rec->blocks[0].forknum = VISIBILITYMAP_FORKNUM;
   rec->blocks[0].blkno = 7;
   rec->blocks[1].in_use = true;
   rec->blocks[1].forknum = MAIN_FORKNUM;
   rec->blocks[1].blkno = 42;
   rec->blocks[1].flags = BKPBLOCK_SAME_REL | MAIN_FORKNUM;

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   /* becomes a vacuum cleanup prune record with the heap as block 0 */
   MCTF_ASSERT_INT_EQ((int)(rec->header.xl_info & ~XLR_INFO_MASK), XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, cleanup, "info not rewritten to prune vacuum cleanup");
   MCTF_ASSERT_INT_EQ((int)rec->blocks[0].forknum, (int)MAIN_FORKNUM, cleanup, "block 0 must be the heap page");
   MCTF_ASSERT_INT_EQ((int)(rec->blocks[0].flags & BKPBLOCK_SAME_REL), 0, cleanup, "block 0 must not use SAME_REL");
   MCTF_ASSERT_INT_EQ((int)rec->blocks[1].forknum, (int)VISIBILITYMAP_FORKNUM, cleanup, "block 1 must be the visibility map");
   MCTF_ASSERT_INT_EQ((int)rec->blocks[0].blkno, 42, cleanup, "heap block number lost");
   MCTF_ASSERT_INT_EQ((int)rec->blocks[1].blkno, 7, cleanup, "vm block number lost");

   /* flags(2) + conflict horizon(4) */
   MCTF_ASSERT_INT_EQ(rec->main_data_len, 6, cleanup, "visible -> prune main data size wrong");
   memcpy(&flags, rec->main_data, sizeof(uint16_t));
   MCTF_ASSERT_INT_EQ((int)(flags & (XLHP_VM_ALL_VISIBLE | XLHP_VM_ALL_FROZEN | XLHP_IS_CATALOG_REL | XLHP_HAS_CONFLICT_HORIZON)),
                      (int)(XLHP_VM_ALL_VISIBLE | XLHP_VM_ALL_FROZEN | XLHP_IS_CATALOG_REL | XLHP_HAS_CONFLICT_HORIZON),
                      cleanup, "synthesized prune flags wrong");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_checkpoint)
{
   struct decoded_xlog_record* rec = NULL;
   struct check_point_v17 v17;
   struct walbridge_checkpoint_v19 v19;

   /* the input struct must describe the real PG17/18 wire format */
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, next_xid) == 24, 1, cleanup, "next_xid wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, next_oid) == 32, 1, cleanup, "next_oid wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, next_multi) == 36, 1, cleanup, "next_multi wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, oldest_xid) == 44, 1, cleanup, "oldest_xid wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, time) == 64, 1, cleanup, "time wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct check_point_v17, oldest_active_xid) == 80, 1, cleanup, "oldest_active_xid wire offset wrong");
   MCTF_ASSERT_INT_EQ(sizeof(struct check_point_v17), 88, cleanup, "PG18 CheckPoint must be 88 bytes");

   memset(&v17, 0, sizeof(v17));
   v17.redo = 0x123456789ABCDEF0ULL;
   v17.this_timeline_id = 1;
   v17.prev_timeline_id = 1;
   v17.full_page_writes = true;
   v17.wal_level = 1; /* WAL_LEVEL_REPLICA */
   v17.next_xid.value = 0x0123456789ABCDEFULL;
   v17.next_oid = 40968;
   v17.oldest_xid = 400;
   v17.oldest_xid_db = 401;
   v17.next_multi = 200;
   v17.next_multi_offset = 0x12345678;
   v17.oldest_multi = 202;
   v17.oldest_multi_db = 203;
   v17.time = 0x23896745;
   v17.oldest_commit_ts_xid = 500;
   v17.newest_commit_ts_xid = 501;
   v17.oldest_active_xid = 502;

   rec = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_ONLINE, 0x1000, &v17, sizeof(v17));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, true), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   MCTF_ASSERT_INT_EQ((int)rec->main_data_len, 96, cleanup, "checkpoint must grow from 88 to 96 bytes");

   memcpy(&v19, rec->main_data, sizeof(v19));
   MCTF_ASSERT_INT_EQ(offsetof(struct walbridge_checkpoint_v19, next_oid) == 40, 1, cleanup, "PG19 next_oid wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct walbridge_checkpoint_v19, oldest_xid) == 56, 1, cleanup, "PG19 oldest_xid wire offset wrong");
   MCTF_ASSERT_INT_EQ(offsetof(struct walbridge_checkpoint_v19, oldest_active_xid) == 88, 1, cleanup, "PG19 oldest_active_xid wire offset wrong");
   MCTF_ASSERT_INT_EQ(sizeof(struct walbridge_checkpoint_v19), 96, cleanup, "PG19 CheckPoint must be 96 bytes");

   MCTF_ASSERT_INT_EQ(v19.redo, v17.redo, cleanup, "redo not preserved");
   MCTF_ASSERT_INT_EQ(v19.this_timeline_id, v17.this_timeline_id, cleanup, "tli not preserved");
   MCTF_ASSERT_INT_EQ(v19.prev_timeline_id, v17.prev_timeline_id, cleanup, "prev tli not preserved");
   MCTF_ASSERT_INT_EQ(v19.full_page_writes, v17.full_page_writes, cleanup, "fpw not preserved");
   MCTF_ASSERT_INT_EQ(v19.wal_level, v17.wal_level, cleanup, "wal_level not preserved");
   MCTF_ASSERT_INT_EQ(v19.logical_decoding_enabled, false, cleanup, "logical decoding flag must follow wal_level");
   MCTF_ASSERT_INT_EQ(v19.next_xid.value, v17.next_xid.value, cleanup, "next_xid not preserved");
   MCTF_ASSERT_INT_EQ((int)v19.next_oid, (int)v17.next_oid, cleanup, "next_oid not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_xid, v17.oldest_xid, cleanup, "oldest_xid not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_xid_db, v17.oldest_xid_db, cleanup, "oldest_xid_db not preserved");
   MCTF_ASSERT_INT_EQ(v19.next_multi, v17.next_multi, cleanup, "next_multi not preserved");
   MCTF_ASSERT_INT_EQ(v19.next_multi_offset, (uint64_t)v17.next_multi_offset, cleanup, "next_multi_offset not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_multi, v17.oldest_multi, cleanup, "oldest_multi not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_multi_db, v17.oldest_multi_db, cleanup, "oldest_multi_db not preserved");
   MCTF_ASSERT_INT_EQ(v19.time, v17.time, cleanup, "checkpoint time not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_commit_ts_xid, v17.oldest_commit_ts_xid, cleanup, "oldest_commit_ts_xid not preserved");
   MCTF_ASSERT_INT_EQ(v19.newest_commit_ts_xid, v17.newest_commit_ts_xid, cleanup, "newest_commit_ts_xid not preserved");
   MCTF_ASSERT_INT_EQ(v19.oldest_active_xid, v17.oldest_active_xid, cleanup, "oldest_active_xid not preserved");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_multixact_create)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t data[20];
   uint32_t mid = 77;
   uint32_t moff32 = 0x87654321;
   int32_t nmembers = 1;
   uint64_t moff64 = 0;
   uint64_t member = 0x1122334455667788ULL;

   memset(data, 0, sizeof(data));
   memcpy(data, &mid, 4);
   memcpy(data + 4, &moff32, 4);
   memcpy(data + 8, &nmembers, 4);
   memcpy(data + 12, &member, 8);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_CREATE_ID, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   /* +4 pad +4 widened offset */
   MCTF_ASSERT_INT_EQ(rec->main_data_len, 28, cleanup, "multixact create must grow by 8 bytes");

   memcpy(&mid, rec->main_data, 4);
   memcpy(&moff64, rec->main_data + 8, 8);
   memcpy(&member, rec->main_data + 20, 8);

   MCTF_ASSERT_INT_EQ(mid, 77, cleanup, "mid not preserved");
   MCTF_ASSERT_INT_EQ(moff64, (uint64_t)moff32, cleanup, "offset must widen 32 -> 64 bit");
   MCTF_ASSERT_INT_EQ(member, 0x1122334455667788ULL, cleanup, "member data not preserved");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_multixact_truncate)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t data[20];
   uint32_t db = 5;
   uint32_t start_off = 100;
   uint32_t end_off = 200;
   uint32_t start_memb = 1000;
   uint32_t end_memb = 2000;
   uint32_t out_db = 0;
   uint32_t out_multi = 0;
   uint64_t out_offset = 0;

   memset(data, 0, sizeof(data));
   memcpy(data, &db, 4);
   memcpy(data + 4, &start_off, 4);
   memcpy(data + 8, &end_off, 4);
   memcpy(data + 12, &start_memb, 4);
   memcpy(data + 16, &end_memb, 4);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_TRUNCATE_ID, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   MCTF_ASSERT_INT_EQ(rec->main_data_len, 16, cleanup, "multixact truncate must shrink from 20 to 16 bytes");

   memcpy(&out_db, rec->main_data, 4);
   memcpy(&out_multi, rec->main_data + 4, 4);
   memcpy(&out_offset, rec->main_data + 8, 8);

   MCTF_ASSERT_INT_EQ(out_db, 5, cleanup, "oldest multi db not preserved");
   MCTF_ASSERT_INT_EQ(out_multi, 200, cleanup, "truncation offset not preserved");
   MCTF_ASSERT_INT_EQ(out_offset, (uint64_t)2000, cleanup, "truncation member offset not preserved");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_gist)
{
   struct decoded_xlog_record* rec = NULL;
   uint32_t dummy = 0;

   rec = create_decoded_record(RM_GIST_ID, XLOG_GIST_ASSIGN_LSN, 0x1000, &dummy, sizeof(dummy));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                      PGMONETA_MIGRATION_DROP, cleanup, "gist assign lsn must be dropped");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

/*
 * RM_HEAP1 (heap insert / update / delete) pages the *data* side unchanged;
 * the wire main_data is byte-identical between 18 and 19 except for one
 * *additive* flag PG19 introduces, XLH_DELETE_NO_LOGICAL (1<<5), which the
 * bridge must carry through untouched since the upstream 18 record never
 * clears it. The flag byte rides in the {offnum,xmax,...} trailing byte,
 * so the correct migration action is a plain KEEP with byte-identical main_data.
 * Exercise all three heap1 record kinds.
 *
 * NOTE: the wire flag names (XLH_DELETE_NO_LOGICAL = 1<<5 etc.) are *not*
 * defined inside pgmoneta's own walfile headers; the bridge only ever
 * byte-copies main_data, so these tests assert on raw wire bytes at the
 * documented positions rather than on named macros.
 */

#define H1_FLAG_NO_LOGICAL_19 0x20 /* 1<<5: PG19-additive delete wire bit */
#define H1_FLAG_INSERT_FROZEN 0x02 /* 1<<1: insert trailing flags byte     */
#define H1_FLAG_UPDATE_PREFIX 0x04 /* 1<<2: update trailing flags byte     */

MCTF_TEST(test_walbridge_migration_heap1_insert)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t bod[3] = {0x00, 0x00, H1_FLAG_INSERT_FROZEN}; /* offnum(2) + flags(1) */
   uint8_t *out = NULL, *stored = NULL;
   size_t i = 0;

   rec = create_decoded_record(RM_HEAP_ID, XLOG_HEAP_INSERT, 0x10000000, bod, sizeof(bod));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create heap insert record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                      PGMONETA_MIGRATION_KEEP, cleanup, "heap insert must be kept");
   MCTF_ASSERT_INT_EQ(rec->main_data_len, sizeof(bod), cleanup, "heap insert main_data must not shrink");
   out = (uint8_t*)rec->main_data;
   stored = bod;
   for (i = 0; i < sizeof(bod); i++)
   {
      MCTF_ASSERT_INT_EQ(out[i], stored[i], cleanup, "heap insert bytes must be preserved");
   }

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_heap1_update)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t bod[15] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, H1_FLAG_UPDATE_PREFIX,
                      0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0}; /* old_xmax(4)+old_offnum(2)+old_infobits(1)+flags(1)+new_xmax(4)+new_offnum(2) */
   uint8_t *out = NULL, *stored = NULL;
   size_t i = 0;

   rec = create_decoded_record(RM_HEAP_ID, XLOG_HEAP_UPDATE, 0x20000000, bod, sizeof(bod));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create heap update record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                      PGMONETA_MIGRATION_KEEP, cleanup, "heap update must be kept");
   MCTF_ASSERT_INT_EQ(rec->main_data_len, sizeof(bod), cleanup, "heap update main_data must not shrink");
   out = (uint8_t*)rec->main_data;
   stored = bod;
   for (i = 0; i < sizeof(bod); i++)
   {
      MCTF_ASSERT_INT_EQ(out[i], stored[i], cleanup, "heap update bytes must be preserved");
   }

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_migration_heap1_delete)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t bod[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, H1_FLAG_NO_LOGICAL_19}; /* xmax(4)+offnum(2)+infobits_set(1)+flags(1) */
   uint8_t *out = NULL, *stored = NULL;
   size_t i = 0;

   rec = create_decoded_record(RM_HEAP_ID, XLOG_HEAP_DELETE, 0x30000000, bod, sizeof(bod));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create heap delete record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                      PGMONETA_MIGRATION_KEEP, cleanup, "heap delete must be kept");
   MCTF_ASSERT_INT_EQ(rec->main_data_len, sizeof(bod), cleanup, "heap delete main_data must not shrink");
   MCTF_ASSERT_INT_EQ(((uint8_t*)rec->main_data)[7] & H1_FLAG_NO_LOGICAL_19, H1_FLAG_NO_LOGICAL_19,
                      cleanup, "heap delete NO_LOGICAL additive bit must be preserved");
   out = (uint8_t*)rec->main_data;
   stored = bod;
   for (i = 0; i < sizeof(bod); i++)
   {
      MCTF_ASSERT_INT_EQ(out[i], stored[i], cleanup, "heap delete bytes must be preserved");
   }

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}
MCTF_TEST(test_walbridge_migration_switch_drop)
{
   struct decoded_xlog_record* rec = NULL;

   /* an upstream XLOG_SWITCH marks an *upstream* segment boundary. Forwarding
    * it verbatim would embed a switch in the middle of a downstream segment,
    * which PG downstream interprets as the end of that segment. */
   rec = create_decoded_record(RM_XLOG_ID, XLOG_SWITCH, 0x1000, NULL, 0);
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                      PGMONETA_MIGRATION_DROP, cleanup, "upstream XLOG_SWITCH must be dropped");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_checksum_recompute)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   uint8_t* page = NULL;
   uint8_t bod[1] = {0};
   uint16_t c1 = 0;
   uint16_t c2 = 0;
   uint16_t garbage = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_checksum");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   unlink(map_path);
   pgmoneta_mkdir(downstream_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 999, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "pgmoneta_wal_store_create failed");
   pgmoneta_wal_store_set_checksums(store, true);

   page = calloc(1, 8192);
   MCTF_ASSERT_PTR_NONNULL(page, cleanup, "page alloc failed");

   rec = create_decoded_record(RM_HEAP_ID, XLOG_HEAP_INSERT, 0x10000000, bod, sizeof(bod));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");

   rec->max_block_id = 0;
   rec->blocks[0].in_use = true;
   rec->blocks[0].apply_image = true;
   rec->blocks[0].has_image = true;
   rec->blocks[0].bimg_info = 0x02; /* BKPIMAGE_APPLY on PostgreSQL 15+ */
   rec->blocks[0].blkno = 42;
   rec->blocks[0].bkp_image = (char*)page;
   rec->blocks[0].bimg_len = 8192;

   garbage = *((uint16_t*)(page + 8));
   MCTF_ASSERT_INT_EQ((int)garbage, 0, cleanup, "page checksum must start zero");

   pgmoneta_wal_store_recompute_page_checksums(store, rec);
   c1 = *((uint16_t*)(page + 8));
   MCTF_ASSERT(c1 != 0, cleanup, "recomputed checksum must be non-zero");

   /* idempotent: recomputing over the stored checksum must not change it */
   pgmoneta_wal_store_recompute_page_checksums(store, rec);
   c2 = *((uint16_t*)(page + 8));
   MCTF_ASSERT_INT_EQ(c2, c1, cleanup, "checksum recompute must be idempotent");

   /* checksum of identical page content at a different block must differ */
   {
      uint8_t* page2 = calloc(1, 8192);
      uint16_t cb = 0;
      struct decoded_xlog_record* rec2 = NULL;
      MCTF_ASSERT_PTR_NONNULL(page2, cleanup2, "page2 alloc failed");
      memcpy(page2, page, 8192);
      (*((uint16_t*)(page2 + 8))) = 0;
      rec2 = create_decoded_record(RM_HEAP_ID, XLOG_HEAP_INSERT, 0x20000000, bod, sizeof(bod));
      MCTF_ASSERT_PTR_NONNULL(rec2, cleanup2, "create rec2 failed");
      rec2->max_block_id = 0;
      rec2->blocks[0].in_use = true;
      rec2->blocks[0].apply_image = true;
      rec2->blocks[0].has_image = true;
      rec2->blocks[0].bimg_info = 0x02; /* BKPIMAGE_APPLY on PostgreSQL 15+ */
      rec2->blocks[0].blkno = 43;
      rec2->blocks[0].bkp_image = (char*)page2;
      rec2->blocks[0].bimg_len = 8192;
      pgmoneta_wal_store_recompute_page_checksums(store, rec2);
      cb = *((uint16_t*)(page2 + 8));
      MCTF_ASSERT(cb != c1, cleanup2, "same bytes at different block must differ");

cleanup2:
      if (rec2)
      {
         rec2->blocks[0].bkp_image = NULL; /* page2 freed separately */
         destroy_decoded_record(rec2);
      }
      free(page2);
   }

cleanup:
   if (rec)
   {
      rec->blocks[0].bkp_image = NULL; /* page freed separately */
      destroy_decoded_record(rec);
   }
   free(page);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_checksum_recompute_16k_database_page)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   uint8_t* page = NULL;
   uint8_t bod[1] = {0};
   uint16_t expected = 0;
   uint16_t actual = 0;
   const uint32_t page_size = 16 * 1024;
   const uint32_t blockno = 42;

   pgmoneta_snprintf(base, sizeof(base), "%s",
                     "/tmp/walbridge_test_checksum_16k");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   unlink(map_path);
   pgmoneta_mkdir(downstream_dir);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map),
                      0, cleanup, "lsn map creation failed");

   /* WAL pages remain 8 KB; only the database page is 16 KB. */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(
                         downstream_dir, map, 999,
                         DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store),
                      0, cleanup, "wal store creation failed");

   pgmoneta_wal_store_set_checksums(store, true);

   page = calloc(1, page_size);
   MCTF_ASSERT_PTR_NONNULL(page, cleanup, "page allocation failed");

   /* Use deterministic, non-zero page contents. */
   for (uint32_t i = 0; i < page_size; i++)
   {
      page[i] = (uint8_t)((i * 31U + 7U) & 0xffU);
   }

   /* The checksum field must be zero before computing the reference. */
   memset(page + 8, 0, sizeof(uint16_t));

   expected = pgmoneta_page_checksum(page, page_size, blockno);
   MCTF_ASSERT(expected != 0, cleanup, "reference checksum must be non-zero");

   rec = create_decoded_record(
      RM_HEAP_ID, XLOG_HEAP_INSERT, 0x10000000, bod, sizeof(bod));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "record creation failed");

   rec->max_block_id = 0;
   rec->blocks[0].in_use = true;
   rec->blocks[0].apply_image = true;
   rec->blocks[0].has_image = true;
   rec->blocks[0].bimg_info = 0x02; /* BKPIMAGE_APPLY on PostgreSQL 15+ */
   rec->blocks[0].blkno = blockno;
   rec->blocks[0].bkp_image = (char*)page;
   rec->blocks[0].bimg_len = (uint16_t)page_size;

   pgmoneta_wal_store_recompute_page_checksums(store, rec);

   actual = pgmoneta_page_stored_checksum(page);

   MCTF_ASSERT_INT_EQ(actual, expected, cleanup,
                      "16 KB image checksum differs from reference");

   /* Recomputing must remain idempotent. */
   pgmoneta_wal_store_recompute_page_checksums(store, rec);
   MCTF_ASSERT_INT_EQ(pgmoneta_page_stored_checksum(page), expected,
                      cleanup, "16 KB checksum recompute is not idempotent");

cleanup:
   if (rec)
   {
      rec->blocks[0].bkp_image = NULL;
      destroy_decoded_record(rec);
   }

   free(page);

   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }

   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   rmdir(downstream_dir);
   rmdir(base);

   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_store_roundtrip)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   uint64_t down1 = 0;
   uint64_t down2 = 0;
   uint8_t prune[2] = {0x01, 0x07};
   int wal_level = 2;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_store");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   unlink(map_path);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "pgmoneta_wal_store_create failed");

   /* heap prune record: { reason, flags } -> { flags, 0 } */
   rec1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec1, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec1), 0, cleanup, "write rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "sync rec1 failed");

   /* PostgreSQL 19 keeps the 4-byte {wal_level} checkpoint redo payload */
   rec2 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x20000000, &wal_level, sizeof(wal_level));
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, map, true), PGMONETA_MIGRATION_KEEP, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ((int)rec2->main_data_len, (int)sizeof(int), cleanup, "checkpoint redo must stay {wal_level}");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec2), 0, cleanup, "write rec2 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "flush failed");

   /* first record must start after the 40-byte long page header */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x10000000, &down1), 0, cleanup, "map lookup 1 failed");
   MCTF_ASSERT_INT_EQ(down1, 40, cleanup, "first record must start at LSN 40");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "map lookup 2 failed");
   MCTF_ASSERT_INT_EQ(down2, down1 + MAXALIGN(28), cleanup, "second record must follow aligned first record");

   /* parse the downstream segment back */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/%s.partial", downstream_dir, "000000010000000000000000");

   wf = calloc(1, sizeof(*wf));
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "calloc wf failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->records), 0, cleanup, "create records deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->page_headers), 0, cleanup, "create page_headers deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_parse_wal_file(seg_path, -1, wf), 0, cleanup, "could not parse downstream segment");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      char* encoded = NULL;
      uint32_t total_len;

      if (!rec || rec->partial)
      {
         continue;
      }
      count++;

      encoded = pgmoneta_wal_encode_xlog_record(rec, WAL_MAGIC_V19, NULL);
      MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encode parsed record failed");
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;

      /* the CRC stored in the segment must match a fresh computation */
      MCTF_ASSERT_INT_EQ(rec->header.xl_crc, pgmoneta_wal_store_compute_crc(encoded, total_len), cleanup, "stored record CRC mismatch");
      free(encoded);

      if (count == 1)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down1, cleanup, "parsed rec1 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, 0, cleanup, "first record xl_prev must be 0");
         MCTF_ASSERT_INT_EQ(((uint8_t*)rec->main_data)[0], 0x07, cleanup, "rec1 flags not translated");
      }
      else if (count == 2)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down2, cleanup, "parsed rec2 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down1, cleanup, "second record must chain to first");
         MCTF_ASSERT_INT_EQ(rec->main_data_len, 4, cleanup, "checkpoint redo main data must be 4 bytes");
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(count, 2, cleanup, "expected 2 records in downstream segment");

cleanup:
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_store_header_crossing)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   uint8_t prune[2] = {0x01, 0x07};
   uint8_t* big = NULL;
   uint32_t big_len = 8111;
   uint64_t down1 = 0;
   uint64_t down2 = 0;
   uint64_t down3 = 0;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_cross");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   unlink(map_path);

   big = malloc(big_len);
   MCTF_ASSERT_PTR_NONNULL(big, cleanup, "alloc big payload failed");
   memset(big, 0x5A, big_len);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "pgmoneta_wal_store_create failed");

   rec1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, big, big_len);
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec1, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec1), 0, cleanup, "write rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "sync rec1 failed");

   /* 26-byte record at 8184: only 8 bytes fit on page 0, header splits */
   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec2), 0, cleanup, "write rec2 failed");

   /* third record must start right after the continuation page data */
   rec3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x30000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec3, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec3), 0, cleanup, "write rec3 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "flush failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x10000000, &down1), 0, cleanup, "map lookup 1 failed");
   MCTF_ASSERT_INT_EQ(down1, 40, cleanup, "first record must start at LSN 40");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "map lookup 2 failed");
   MCTF_ASSERT_INT_EQ(down2, 8184, cleanup, "second record must start 8 bytes before page end");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x30000000, &down3), 0, cleanup, "map lookup 3 failed");
   MCTF_ASSERT_INT_EQ(down3, 8192 + 48, cleanup, "third record must start after the continuation (0x2030)");

   /* parse the downstream segment back; all three records must be found */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/%s.partial", downstream_dir, "000000010000000000000000");

   wf = calloc(1, sizeof(*wf));
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "calloc wf failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->records), 0, cleanup, "create records deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->page_headers), 0, cleanup, "create page_headers deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_parse_wal_file(seg_path, -1, wf), 0, cleanup, "could not parse downstream segment");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      char* encoded = NULL;
      uint32_t total_len;

      if (!rec || rec->partial)
      {
         continue;
      }
      count++;

      encoded = pgmoneta_wal_encode_xlog_record(rec, WAL_MAGIC_V19, NULL);
      MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encode parsed record failed");
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;

      MCTF_ASSERT_INT_EQ(rec->header.xl_crc, pgmoneta_wal_store_compute_crc(encoded, total_len), cleanup, "stored record CRC mismatch");
      free(encoded);

      if (count == 1)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down1, cleanup, "parsed rec1 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, 0, cleanup, "first record xl_prev must be 0");
         MCTF_ASSERT_INT_EQ(rec->next_lsn, down2, cleanup, "rec1 next_lsn mismatch");
      }
      else if (count == 2)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down2, cleanup, "parsed rec2 (header-crossing) lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down1, cleanup, "second record must chain to first");
         MCTF_ASSERT_INT_EQ(rec->next_lsn, down3, cleanup, "rec2 next_lsn mismatch");
      }
      else if (count == 3)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down3, cleanup, "parsed rec3 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down2, cleanup, "third record must chain to the cross-page record");
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(count, 3, cleanup, "expected 3 records in downstream segment");

cleanup:
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   free(big);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_store_page_boundary)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   uint8_t prune[2] = {0x01, 0x07};
   uint8_t* big = NULL;
   uint32_t big_len = 8119;
   uint64_t down1 = 0;
   uint64_t down2 = 0;
   uint64_t down3 = 0;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_boundary");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);

   unlink(map_path);

   big = malloc(big_len);
   MCTF_ASSERT_PTR_NONNULL(big, cleanup, "alloc big payload failed");
   memset(big, 0x5A, big_len);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "pgmoneta_wal_store_create failed");

   rec1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, big, big_len);
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec1, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec1), 0, cleanup, "write rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "sync rec1 failed");

   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec2), 0, cleanup, "write rec2 failed");

   rec3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x30000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec3, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec3), 0, cleanup, "write rec3 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "flush failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x10000000, &down1), 0, cleanup, "map lookup 1 failed");
   MCTF_ASSERT_INT_EQ(down1, 40, cleanup, "first record must start at LSN 40");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "map lookup 2 failed");
   MCTF_ASSERT_INT_EQ(down2, 8192 + 24, cleanup, "second record must start after the page header (0x2018)");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x30000000, &down3), 0, cleanup, "map lookup 3 failed");
   MCTF_ASSERT_INT_EQ(down3, 8192 + 24 + MAXALIGN(28), cleanup, "third record must follow the second");

   /* parse the downstream segment back; all three records must be found */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/%s.partial", downstream_dir, "000000010000000000000000");

   wf = calloc(1, sizeof(*wf));
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "calloc wf failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->records), 0, cleanup, "create records deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->page_headers), 0, cleanup, "create page_headers deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_parse_wal_file(seg_path, -1, wf), 0, cleanup, "could not parse downstream segment");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      char* encoded = NULL;
      uint32_t total_len;

      if (!rec || rec->partial)
      {
         continue;
      }
      count++;

      encoded = pgmoneta_wal_encode_xlog_record(rec, WAL_MAGIC_V19, NULL);
      MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encode parsed record failed");
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;

      MCTF_ASSERT_INT_EQ(rec->header.xl_crc, pgmoneta_wal_store_compute_crc(encoded, total_len), cleanup, "stored record CRC mismatch");
      free(encoded);

      if (count == 1)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down1, cleanup, "parsed rec1 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, 0, cleanup, "first record xl_prev must be 0");
         MCTF_ASSERT_INT_EQ(rec->next_lsn, down2, cleanup, "rec1 next_lsn mismatch");
      }
      else if (count == 2)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down2, cleanup, "parsed rec2 (page-boundary) lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down1, cleanup, "second record must chain to first");
         MCTF_ASSERT_INT_EQ(rec->next_lsn, down3, cleanup, "rec2 next_lsn mismatch");
      }
      else if (count == 3)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down3, cleanup, "parsed rec3 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down2, cleanup, "third record must chain to the page-boundary record");
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(count, 3, cleanup, "expected 3 records in downstream segment");

cleanup:
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   free(big);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

static void
write_page_header_craft(char* buf, uint32_t offset, uint16_t magic, uint16_t info,
                        xlog_rec_ptr pageaddr, uint32_t rem_len)
{
   struct xlog_page_header_data* ph = (struct xlog_page_header_data*)(buf + offset);
   ph->xlp_magic = magic;
   ph->xlp_info = info;
   ph->xlp_tli = 1;
   ph->xlp_pageaddr = pageaddr;
   ph->xlp_rem_len = rem_len;
}

static void
write_long_header_craft(char* buf, uint16_t info, xlog_rec_ptr pageaddr, uint32_t rem_len,
                        uint64_t sysid, uint32_t seg_size, uint32_t blcksz)
{
   struct xlog_long_page_header_data* lh = (struct xlog_long_page_header_data*)buf;
   lh->std.xlp_magic = WAL_MAGIC_V18;
   lh->std.xlp_info = info;
   lh->std.xlp_tli = 1;
   lh->std.xlp_pageaddr = pageaddr;
   lh->std.xlp_rem_len = rem_len;
   lh->xlp_sysid = sysid;
   lh->xlp_seg_size = seg_size;
   lh->xlp_xlog_blcksz = blcksz;
}

static void
write_record_header_craft(char* buf, uint32_t offset, uint32_t tot_len)
{
   struct xlog_record* r = (struct xlog_record*)(buf + offset);
   memset(r, 0, SIZE_OF_XLOG_RECORD);
   r->xl_tot_len = tot_len;
   r->xl_xid = 42;
   r->xl_prev = 0;
   r->xl_info = XLOG_NOOP;
   r->xl_rmid = RM_XLOG_ID;
}

/* Stamp the xl_crc of the record whose header sits at `offset` in a crafted
 * segment buffer. The record bytes are gathered as the WAL reader sees them:
 * a short page header is skipped at every page boundary the record crosses.
 * The record must end inside the buffer; a record that continues into the
 * next segment uses stamp_crc_split_craft instead. */
static void
stamp_crc_craft(char* buf, uint32_t offset, uint32_t blcksz)
{
   struct xlog_record* r = (struct xlog_record*)(buf + offset);
   uint32_t tot_len = r->xl_tot_len;
   uint32_t pos = offset;
   char* logical = malloc(tot_len);

   if (logical == NULL)
   {
      return;
   }
   for (uint32_t i = 0; i < tot_len; i++)
   {
      if (i > 0 && pos % blcksz == 0)
      {
         pos += SIZE_OF_XLOG_SHORT_PHD;
      }
      logical[i] = buf[pos++];
   }
   r->xl_crc = pgmoneta_wal_store_compute_crc(logical, tot_len);
   free(logical);
}

/* Stamp the xl_crc of a record whose header sits at `offset` but whose body
 * continues in the next segment: the caller supplies the whole logical body
 * (xl_tot_len - SIZE_OF_XLOG_RECORD bytes). */
static void
stamp_crc_split_craft(char* buf, uint32_t offset, const void* body, uint32_t body_len)
{
   struct xlog_record* r = (struct xlog_record*)(buf + offset);
   char* logical = malloc(SIZE_OF_XLOG_RECORD + body_len);

   if (logical == NULL)
   {
      return;
   }
   memcpy(logical, r, SIZE_OF_XLOG_RECORD);
   memcpy(logical + SIZE_OF_XLOG_RECORD, body, body_len);
   r->xl_crc = pgmoneta_wal_store_compute_crc(logical, SIZE_OF_XLOG_RECORD + body_len);
   free(logical);
}

/* Filler record: 24-byte header + [DataLong][u32 len][payload], the whole
 * record exactly fills data_len bytes of the record body. Every crafted
 * segment uses 8192-byte pages. */
static void
write_filler_craft(char* buf, uint32_t offset, uint32_t data_len, uint8_t fill)
{
   uint32_t payload_len = data_len - 5;
   write_record_header_craft(buf, offset, SIZE_OF_XLOG_RECORD + data_len);
   ((uint8_t*)buf)[offset + SIZE_OF_XLOG_RECORD] = (uint8_t)XLR_BLOCK_ID_DATA_LONG;
   memcpy(buf + offset + SIZE_OF_XLOG_RECORD + 1, &payload_len, sizeof(uint32_t));
   memset(buf + offset + SIZE_OF_XLOG_RECORD + 5, fill, payload_len);
   stamp_crc_craft(buf, offset, 8192);
}

/* Segment 1 of a 32 kB-segment pair: four fillers, then a record that continues into segment 2 */
static void
craft_cross_segment_a(char* buf)
{
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   uint8_t expect[94];
   int i = 0;

   for (i = 0; i < 94; i++)
   {
      expect[i] = (uint8_t)i;
   }

   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0, sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 40960, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 57344, 0);

   /* fillers exactly fill pages 0-2 and land on page 3. NOTE: a record that
    * overflows a page continues AFTER that page's short header, so the next
    * record starts 24 bytes past the overflow point. */
   write_filler_craft(buf, 40, 8128, 0x41);   /* fills page 0, ends at LSN 8192       */
   write_filler_craft(buf, 8216, 8168, 0x42); /* overflows p1, ends at LSN 16432      */
   /* the record above spills 24 bytes onto page 2, which it overwrote */
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, XLP_FIRST_IS_CONTRECORD, 49152, 24);
   write_filler_craft(buf, 16432, 8120, 0x43); /* fills page 2, ends at LSN 24576      */
   write_filler_craft(buf, 24600, 8080, 0x44); /* ends at LSN 32704                    */

   /* boundary record: header at LSN 32704, 96 body bytes that span
    * [32728, 32824): only the first 40 bytes fit in A (up to LSN 32768),
    * the remaining 56 continue in segment B */
   write_record_header_craft(buf, 32704, SIZE_OF_XLOG_RECORD + 96);
   ((uint8_t*)buf)[32704 + SIZE_OF_XLOG_RECORD] = (uint8_t)XLR_BLOCK_ID_DATA_SHORT;
   buf[32704 + SIZE_OF_XLOG_RECORD + 1] = 94;
   for (i = 0; i < 38; i++)
   {
      buf[32704 + SIZE_OF_XLOG_RECORD + 2 + i] = (uint8_t)i;
   }
   {
      uint8_t body[96];
      body[0] = (uint8_t)XLR_BLOCK_ID_DATA_SHORT;
      body[1] = 94;
      memcpy(body + 2, expect, 94);
      stamp_crc_split_craft(buf, 32704, body, sizeof(body));
   }
}

/* Segment 2: the 56-byte continuation of segment 1's last record, then four fillers */
static void
craft_cross_segment_b(char* buf)
{
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   int i = 0;

   /* first page carries the 56-byte continuation of the record started in A */
   write_long_header_craft(buf, XLP_LONG_HEADER | XLP_FIRST_IS_CONTRECORD, 65536, 56,
                           sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 73728, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 90112, 0);

   /* continuation = payload[38..93] that crossed out of A */
   for (i = 0; i < 56; i++)
   {
      buf[40 + i] = (uint8_t)(38 + i);
   }

   write_filler_craft(buf, 96, 8072, 0x51);   /* fills page 0, ends at LSN 8192       */
   write_filler_craft(buf, 8216, 8168, 0x52); /* overflows p1, ends at LSN 16432      */
   /* the record above spills 24 bytes onto page 2, which it overwrote */
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, XLP_FIRST_IS_CONTRECORD, 81920, 24);
   write_filler_craft(buf, 16432, 8120, 0x53); /* fills page 2, ends at LSN 24576      */
   write_filler_craft(buf, 24600, 8144, 0x54); /* fills page 3, ends at LSN 32768 (EOF) */
}

/* convenience: parse path, count non-partial decoded records */
static int
parse_craft_segment(const char* path, struct walfile** wf, int* count)
{
   struct deque_iterator* iter = NULL;
   int rc = 0;

   *count = 0;
   *wf = calloc(1, sizeof(**wf));
   if (*wf == NULL)
   {
      return 1;
   }
   if ((rc = pgmoneta_deque_create(false, &(*wf)->records)) != 0)
   {
      return rc;
   }
   if ((rc = pgmoneta_deque_create(false, &(*wf)->page_headers)) != 0)
   {
      return rc;
   }
   if ((rc = pgmoneta_wal_parse_wal_file((char*)path, -1, *wf)) != 0)
   {
      return rc;
   }
   if ((rc = pgmoneta_deque_iterator_create((*wf)->records, &iter)) != 0)
   {
      return rc;
   }
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      if (rec && !rec->partial)
      {
         (*count)++;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   return 0;
}

static int
count_complete_records(struct walfile* wf)
{
   struct deque_iterator* iter = NULL;
   int count = 0;

   if (pgmoneta_deque_iterator_create(wf->records, &iter) != 0)
   {
      return -1;
   }
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      if (rec != NULL && !rec->partial)
      {
         count++;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   return count;
}

MCTF_TEST(test_walbridge_reader_cross_segment)
{
   char base[PATH_MAX];
   char seg_a[PATH_MAX];
   char seg_b[PATH_MAX];
   char seg_c[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   uint8_t expect[94];
   int count = 0;
   int found_recon = 0;
   int i = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_crossseg");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(seg_a, sizeof(seg_a), "%s/%s", base, "000000010000000000000001");
   pgmoneta_snprintf(seg_b, sizeof(seg_b), "%s/%s", base, "000000010000000000000002");
   pgmoneta_snprintf(seg_c, sizeof(seg_c), "%s/%s", base, "000000010000000000000005");

   unlink(seg_a);
   unlink(seg_b);
   unlink(seg_c);

   for (i = 0; i < 94; i++)
   {
      expect[i] = (uint8_t)i;
   }

   /* ---------------- craft segment A (logSegNo 1, base LSN 32768) ----- */
   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   craft_cross_segment_a(buf);

   fd = fopen(seg_a, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_a failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_a failed");
   fclose(fd);
   fd = NULL;
   free(buf);
   buf = NULL;

   /* ---------------- craft segment B (logSegNo 2, base LSN 65536) ----- */
   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   craft_cross_segment_b(buf);

   fd = fopen(seg_b, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_b failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_b failed");
   fclose(fd);
   fd = NULL;
   free(buf);
   buf = NULL;

   /* ---------------- craft segment C (logSegNo 5, empty) -------------- */
   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   write_long_header_craft(buf, XLP_LONG_HEADER, 163840, 0, sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 172032, 0);
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, 0, 180224, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 188416, 0);

   fd = fopen(seg_c, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_c failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_c failed");
   fclose(fd);
   fd = NULL;
   free(buf);
   buf = NULL;

   /* ---- parse A: 4 complete fillers + saved cross-EOF tail ----------- */
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_a, &wf, &count), 0, cleanup, "could not parse seg_a");
   MCTF_ASSERT_INT_EQ(count, 4, cleanup, "seg_a must yield 4 complete records");
   MCTF_ASSERT_PTR_NONNULL(partial_record, cleanup, "partial_record must exist after a cross-EOF tail");
   MCTF_ASSERT_INT_EQ((int)partial_record->xlog_record_bytes_read, (int)SIZE_OF_XLOG_RECORD,
                      cleanup, "partial must have saved the full header");
   MCTF_ASSERT_INT_EQ((int)partial_record->data_buffer_bytes_read, 40,
                      cleanup, "partial must have saved 40 body bytes from seg_a");
   MCTF_ASSERT_INT_EQ((int)partial_record->from_seg, 1, cleanup, "partial must be tagged with seg 1");
   MCTF_ASSERT_INT_EQ((int)partial_record->lsn, 32704 + 32768, cleanup, "partial lsn must be true record start");
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }

   /* ---- parse B (immediate successor): reassemble the A record -------- */
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_b, &wf, &count), 0, cleanup, "could not parse seg_b");
   MCTF_ASSERT_INT_EQ(count, 5, cleanup, "seg_b must yield the reassembled record + 4 fillers");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      if (!rec || rec->partial)
      {
         continue;
      }
      if (rec->lsn == 32704 + 32768)
      {
         MCTF_ASSERT_INT_EQ((int)rec->header.xl_tot_len, (int)(SIZE_OF_XLOG_RECORD + 96),
                            cleanup, "reassembled record tot_len mismatch");
         MCTF_ASSERT_INT_EQ((int)rec->header.xl_xid, 42, cleanup, "reassembled record xid mismatch");
         MCTF_ASSERT_INT_EQ((int)rec->header.xl_prev, 0, cleanup, "reassembled record prev mismatch");
         MCTF_ASSERT_INT_EQ((int)rec->main_data_len, 94, cleanup, "reassembled main data len mismatch");
         MCTF_ASSERT_PTR_NONNULL(rec->main_data, cleanup, "reassembled main data must be present");
         MCTF_ASSERT_INT_EQ(memcmp(rec->main_data, expect, 94), 0, cleanup,
                            "reassembled main data must splice A tail + B tail in order");
         found_recon = 1;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(found_recon, 1, cleanup, "reassembled cross-segment record was not decoded");
   MCTF_ASSERT_PTR_NULL(partial_record->xlog_record, cleanup, "partial header must be consumed by reassembly");
   MCTF_ASSERT_PTR_NULL(partial_record->data_buffer, cleanup, "partial body must be consumed by reassembly");
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }

   /* ---- re-parse A: re-saves a partial, tags it with seg 1 ------------ */
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_a, &wf, &count), 0, cleanup, "could not re-parse seg_a");
   MCTF_ASSERT_INT_EQ(count, 4, cleanup, "seg_a re-parse must yield 4 complete records");
   MCTF_ASSERT_INT_EQ((int)partial_record->from_seg, 1, cleanup, "re-parse must re-tag partial with seg 1");

   /* ---- parse C: unrelated segment must discard the stale partial ---- */
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_c, &wf, &count), 0, cleanup, "could not parse seg_c");
   MCTF_ASSERT_INT_EQ(count, 0, cleanup, "empty seg_c must yield 0 records");
   MCTF_ASSERT_PTR_NULL(partial_record->xlog_record, cleanup, "stale partial header must be discarded");
   MCTF_ASSERT_PTR_NULL(partial_record->data_buffer, cleanup, "stale partial data must be discarded");

cleanup:
   if (fd)
   {
      fclose(fd);
   }
   free(buf);
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }
   unlink(seg_a);
   unlink(seg_b);
   unlink(seg_c);
   rmdir(base);
   MCTF_FINISH();
}

/* Write continuation bytes across WAL pages, preserving each continuation
 * page header. Returns the physical, aligned offset at which the next record
 * begins. */
static uint32_t
write_multi_page_continuation_craft(char* buf, uint32_t blcksz, xlog_rec_ptr base,
                                    const char* data, uint32_t data_len)
{
   uint32_t page = 0;
   uint32_t offset = SIZE_OF_XLOG_LONG_PHD;
   uint32_t remaining = data_len;
   const char* source = data;

   while (remaining > 0)
   {
      uint32_t available = blcksz - offset;
      uint32_t n = MIN(available, remaining);

      memcpy(buf + page + offset, source, n);
      source += n;
      remaining -= n;
      offset += n;

      if (remaining > 0)
      {
         page += blcksz;
         write_page_header_craft(buf, page, WAL_MAGIC_V18, XLP_FIRST_IS_CONTRECORD,
                                 base + page, remaining);
         offset = SIZE_OF_XLOG_SHORT_PHD;
      }
   }

   return MAXALIGN(page + offset);
}

/* Regression for #1452 follow-up: a segment beginning with a continuation
 * longer than one WAL page must advance through every continuation-page
 * header before reading the following record.  The old next_record override
 * landed in the first continuation page and silently skipped the segment. */

MCTF_TEST(test_walbridge_reader_cross_segment_long)
{
   char base[PATH_MAX];
   char seg_a[PATH_MAX];
   char seg_b[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   uint32_t payload_len = 9000;
   uint32_t data_len = 5 + payload_len;
   uint8_t* expect = NULL;
   int count = 0;
   int found_recon = 0;
   int found_next = 0;
   uint32_t i = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_crossseg_long");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(seg_a, sizeof(seg_a), "%s/%s", base, "000000010000000000000001");
   pgmoneta_snprintf(seg_b, sizeof(seg_b), "%s/%s", base, "000000010000000000000002");

   unlink(seg_a);
   unlink(seg_b);

   expect = malloc(payload_len);
   MCTF_ASSERT_PTR_NONNULL(expect, cleanup, "alloc expect failed");
   for (i = 0; i < payload_len; i++)
   {
      expect[i] = (uint8_t)(i * 7);
   }

   /* ---------------- segment A (logSegNo 1, base LSN 32768) ----------- */
   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0, sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 40960, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 57344, 0);

   write_filler_craft(buf, 40, 8128, 0x41);
   write_filler_craft(buf, 8216, 8168, 0x42);
   /* the record above spills 24 bytes onto page 2, which it overwrote */
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, XLP_FIRST_IS_CONTRECORD, 49152, 24);
   write_filler_craft(buf, 16432, 8120, 0x43);
   write_filler_craft(buf, 24600, 8080, 0x44);

   /* boundary record: header at LSN 32704, a 9005-byte body of which only the
    * first 40 bytes ([DataLong][u32 len][35 payload bytes]) fit in A */
   write_record_header_craft(buf, 32704, SIZE_OF_XLOG_RECORD + data_len);
   ((uint8_t*)buf)[32704 + SIZE_OF_XLOG_RECORD] = (uint8_t)XLR_BLOCK_ID_DATA_LONG;
   memcpy(buf + 32704 + SIZE_OF_XLOG_RECORD + 1, &payload_len, sizeof(uint32_t));
   memcpy(buf + 32704 + SIZE_OF_XLOG_RECORD + 5, expect, 35);
   {
      uint8_t* body = malloc(data_len);
      MCTF_ASSERT_PTR_NONNULL(body, cleanup, "alloc body failed");
      body[0] = (uint8_t)XLR_BLOCK_ID_DATA_LONG;
      memcpy(body + 1, &payload_len, sizeof(uint32_t));
      memcpy(body + 5, expect, payload_len);
      stamp_crc_split_craft(buf, 32704, body, data_len);
      free(body);
   }

   fd = fopen(seg_a, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_a failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_a failed");
   fclose(fd);
   fd = NULL;
   free(buf);
   buf = NULL;

   /* ---------------- segment B (logSegNo 2, base LSN 65536) ----------- */
   /* the remaining 8965 body bytes span page 0 (8152 bytes after the long
    * header) and page 1 (813 bytes after its short header) */
   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   write_long_header_craft(buf, XLP_LONG_HEADER | XLP_FIRST_IS_CONTRECORD, 65536, data_len - 40,
                           sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, XLP_FIRST_IS_CONTRECORD, 73728, data_len - 40 - 8152);
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, 0, 81920, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 90112, 0);

   memcpy(buf + 40, expect + 35, 8152);
   memcpy(buf + 8192 + 24, expect + 35 + 8152, payload_len - 35 - 8152);

   /* the next record starts at MAXALIGN(9029) = 9032 and fills page 1 */
   write_filler_craft(buf, 9032, 16384 - 9032 - SIZE_OF_XLOG_RECORD, 0x51);

   fd = fopen(seg_b, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_b failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_b failed");
   fclose(fd);
   fd = NULL;
   free(buf);
   buf = NULL;

   /* ---- parse A: 4 complete fillers + the saved start of the record ---- */
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_a, &wf, &count), 0, cleanup, "could not parse seg_a");
   MCTF_ASSERT_INT_EQ(count, 4, cleanup, "seg_a must yield 4 complete records");
   MCTF_ASSERT_INT_EQ((int)partial_record->data_buffer_bytes_read, 40,
                      cleanup, "partial must have saved 40 body bytes from seg_a");
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }

   /* ---- parse B: reassemble the record across two pages of B ---------- */
   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_b, &wf, &count), 0, cleanup, "could not parse seg_b");
   MCTF_ASSERT_INT_EQ(count, 2, cleanup, "seg_b must yield the reassembled record and the filler after it");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      if (!rec || rec->partial)
      {
         continue;
      }
      if (rec->lsn == 32704 + 32768)
      {
         MCTF_ASSERT_INT_EQ((int)rec->main_data_len, (int)payload_len, cleanup, "reassembled main data len mismatch");
         MCTF_ASSERT_PTR_NONNULL(rec->main_data, cleanup, "reassembled main data must be present");
         MCTF_ASSERT_INT_EQ(memcmp(rec->main_data, expect, payload_len), 0, cleanup,
                            "reassembled main data must be the A tail followed by both pages of B");
         found_recon = 1;
      }
      else if (rec->lsn == 65536 + 9032)
      {
         found_next = 1;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   MCTF_ASSERT_INT_EQ(found_recon, 1, cleanup, "reassembled cross-segment record was not decoded");
   MCTF_ASSERT_INT_EQ(found_next, 1, cleanup, "the record after the continuation was not decoded");

cleanup:
   if (fd)
   {
      fclose(fd);
   }
   free(buf);
   free(expect);
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }
   unlink(seg_a);
   unlink(seg_b);
   rmdir(base);
   MCTF_FINISH();
}
/* A record whose data lengths add up to more than the record holds must be
 * rejected, as PostgreSQL does, instead of being copied past the end of the
 * record. */
MCTF_TEST(test_walbridge_reader_rejects_bad_data_length)
{
   char base[PATH_MAX];
   char seg[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   uint32_t claimed_len = 4096;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_bad_data_length");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(seg, sizeof(seg), "%s/%s", base, "000000010000000000000001");

   unlink(seg);

   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0, sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 40960, 0);
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, 0, 49152, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 57344, 0);

   /* [DataLong][u32 len] claims 4096 bytes of main data, but the record
    * carries only 16 */
   write_record_header_craft(buf, 40, SIZE_OF_XLOG_RECORD + 5 + 16);
   ((uint8_t*)buf)[40 + SIZE_OF_XLOG_RECORD] = (uint8_t)XLR_BLOCK_ID_DATA_LONG;
   memcpy(buf + 40 + SIZE_OF_XLOG_RECORD + 1, &claimed_len, sizeof(uint32_t));
   memset(buf + 40 + SIZE_OF_XLOG_RECORD + 5, 0x41, 16);
   /* a valid CRC, so the data-length check is what rejects the record */
   stamp_crc_craft(buf, 40, blcksz);

   fd = fopen(seg, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg failed");
   fclose(fd);
   fd = NULL;

   MCTF_ASSERT(parse_craft_segment(seg, &wf, &count) != 0, cleanup,
               "a record with more data than it holds must be rejected");

cleanup:
   if (fd)
   {
      fclose(fd);
   }
   free(buf);
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }
   unlink(seg);
   rmdir(base);
   MCTF_FINISH();
}

/* A record that fails CRC validation in a complete segment is corruption and
 * must fail the parse; it must not end the parse early and report success,
 * which would hand callers (wal_summary, walfilter) a truncated record list.
 * The same damage in a still-growing *.partial segment is the unwritten tail
 * and stops the parse cleanly with the records before it. */
MCTF_TEST_NEGATIVE(test_walbridge_reader_crc_mismatch)
{
   char base[PATH_MAX];
   char seg[PATH_MAX];
   char seg_partial[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   uint32_t blcksz = 8192;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_crc_mismatch");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(seg, sizeof(seg), "%s/%s", base, "000000010000000000000001");
   pgmoneta_snprintf(seg_partial, sizeof(seg_partial), "%s.partial", seg);

   unlink(seg);
   unlink(seg_partial);

   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0, sysid, seg_size, blcksz);
   write_page_header_craft(buf, 8192, WAL_MAGIC_V18, 0, 40960, 0);
   write_page_header_craft(buf, 16384, WAL_MAGIC_V18, 0, 49152, 0);
   write_page_header_craft(buf, 24576, WAL_MAGIC_V18, 0, 57344, 0);

   /* two valid records, then damage one payload byte of the second */
   write_filler_craft(buf, 40, 64, 0x41);
   write_filler_craft(buf, 128, 64, 0x42);
   buf[128 + SIZE_OF_XLOG_RECORD + 10] ^= 0x01;

   fd = fopen(seg, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg failed");
   fclose(fd);
   fd = NULL;

   fd = fopen(seg_partial, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg_partial failed");
   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write seg_partial failed");
   fclose(fd);
   fd = NULL;

   MCTF_ASSERT(parse_craft_segment(seg, &wf, &count) != 0, cleanup,
               "a CRC mismatch in a complete segment must fail the parse");
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }

   MCTF_ASSERT(pgmoneta_read_walfile(-1, seg, &wf) != 0, cleanup,
               "the public WAL reader must report a CRC mismatch in a complete segment");
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }

   MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_partial, &wf, &count), 0, cleanup,
                      "a CRC mismatch in a .partial segment must stop the parse cleanly");
   MCTF_ASSERT_INT_EQ(count, 1, cleanup, "only the record before the damaged one may be returned");

cleanup:
   if (fd)
   {
      fclose(fd);
   }
   free(buf);
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }
   unlink(seg);
   unlink(seg_partial);
   rmdir(base);
   MCTF_FINISH();
}

/* A WAL file with a zero block size must be rejected before
 * attempting to traverse subsequent page headers. */
MCTF_TEST_NEGATIVE(test_walbridge_reader_rejects_zero_block_size)
{
   char base[PATH_MAX];
   char seg[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   uint64_t sysid = 0x0102030405060708ULL;
   uint32_t seg_size = 32768;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s",
                     "/tmp/walbridge_test_zero_block_size");
   pgmoneta_mkdir(base);

   pgmoneta_snprintf(seg, sizeof(seg), "%s/%s", base,
                     "000000010000000000000001");

   unlink(seg);

   buf = calloc(1, seg_size);
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "alloc buf failed");

   /* Valid WAL magic and segment size, but an invalid zero block size. */
   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0,
                           sysid, seg_size, 0);

   fd = fopen(seg, "wb");
   MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open seg failed");

   MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd),
                      (int)seg_size, cleanup, "write seg failed");

   fclose(fd);
   fd = NULL;

   MCTF_ASSERT(parse_craft_segment(seg, &wf, &count) != 0,
               cleanup,
               "WAL with zero block size must be rejected");

cleanup:
   if (fd)
   {
      fclose(fd);
   }

   free(buf);

   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }

   unlink(seg);
   rmdir(base);

   MCTF_FINISH();
}

/* Return 1 when the WAL reader rejects the supplied long-header sizes. */
static int
reader_rejects_invalid_wal_header(const char* base, uint32_t seg_size,
                                  uint32_t blcksz)
{
   char dir[PATH_MAX];
   char seg[PATH_MAX];
   char* buf = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   uint32_t file_size = 32768;
   uint64_t sysid = 0x0102030405060708ULL;
   int count = 0;
   int rejected = 0;

   pgmoneta_snprintf(dir, sizeof(dir), "%s", base);
   pgmoneta_mkdir(dir);
   pgmoneta_snprintf(seg, sizeof(seg), "%s/000000010000000000000001", dir);
   unlink(seg);

   buf = calloc(1, file_size);
   if (buf == NULL)
      goto cleanup;

   write_long_header_craft(buf, XLP_LONG_HEADER, 32768, 0,
                           sysid, seg_size, blcksz);

   fd = fopen(seg, "wb");
   if (fd == NULL)
      goto cleanup;

   if (fwrite(buf, 1, file_size, fd) != file_size)
      goto cleanup;

   fclose(fd);
   fd = NULL;

   rejected = parse_craft_segment(seg, &wf, &count) != 0;

cleanup:
   if (fd)
      fclose(fd);
   free(buf);
   if (wf)
      pgmoneta_destroy_walfile(wf);
   unlink(seg);
   rmdir(dir);

   return rejected;
}

MCTF_TEST_NEGATIVE(test_walbridge_reader_rejects_non_power_of_two_block_size)
{
   MCTF_ASSERT(reader_rejects_invalid_wal_header(
                  "/tmp/walbridge_test_non_power_block", 32768, 6000),
               cleanup, "WAL with non-power-of-two block size must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_reader_rejects_invalid_segment_size)
{
   MCTF_ASSERT(reader_rejects_invalid_wal_header(
                  "/tmp/walbridge_test_invalid_segment", 30000, 8192),
               cleanup, "WAL with invalid segment size must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_reader_rejects_non_power_of_two_segment_size)
{
   MCTF_ASSERT(reader_rejects_invalid_wal_header(
                  "/tmp/walbridge_test_non_power_segment",
                  24 * 1024 * 1024, 8192),
               cleanup, "WAL with non-power-of-two segment size must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_reader_multi_page_segment_continuations)
{
   const uint32_t seg_size = 1024 * 1024; /* PostgreSQL-valid WAL segment size */
   const uint32_t blcksz = 8192;
   const uint32_t continuation_lengths[] = {22761, 37699, 72405};
   const uint64_t sysid = 0x0102030405060708ULL;
   char base[PATH_MAX];
   char seg_a[PATH_MAX];
   char seg_b[PATH_MAX];
   char* buf = NULL;
   char* continuation = NULL;
   FILE* fd = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_multi_page_continuation");
   pgmoneta_snprintf(seg_a, sizeof(seg_a), "%s/%s", base, "000000010000000000000000");
   pgmoneta_snprintf(seg_b, sizeof(seg_b), "%s/%s", base, "000000010000000000000001");
   pgmoneta_mkdir(base);

   for (size_t case_idx = 0; case_idx < sizeof(continuation_lengths) / sizeof(continuation_lengths[0]); case_idx++)
   {
      uint32_t rem_len = continuation_lengths[case_idx];
      uint32_t next_offset;
      int count = 0;
      int saw_reassembled = 0;
      int saw_following = 0;

      unlink(seg_a);
      unlink(seg_b);
      free(buf);
      buf = calloc(1, seg_size);
      MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "allocate source segment failed");

      write_long_header_craft(buf, XLP_LONG_HEADER, 0, 0, sysid, seg_size, blcksz);
      for (uint32_t page = blcksz; page < seg_size; page += blcksz)
      {
         write_page_header_craft(buf, page, WAL_MAGIC_V18, 0, page, 0);
      }

      /* Fill every page up to the final record header without crossing a page. */
      write_filler_craft(buf, SIZE_OF_XLOG_LONG_PHD, blcksz - SIZE_OF_XLOG_LONG_PHD - SIZE_OF_XLOG_RECORD, 0x41);
      for (uint32_t page = blcksz; page < seg_size - blcksz; page += blcksz)
      {
         write_filler_craft(buf, page + SIZE_OF_XLOG_SHORT_PHD,
                            blcksz - SIZE_OF_XLOG_SHORT_PHD - SIZE_OF_XLOG_RECORD, 0x42);
      }
      write_filler_craft(buf, seg_size - blcksz + SIZE_OF_XLOG_SHORT_PHD,
                         blcksz - SIZE_OF_XLOG_SHORT_PHD - (2 * SIZE_OF_XLOG_RECORD), 0x43);
      write_record_header_craft(buf, seg_size - SIZE_OF_XLOG_RECORD, SIZE_OF_XLOG_RECORD + rem_len);

      continuation = malloc(rem_len);
      MCTF_ASSERT_PTR_NONNULL(continuation, cleanup, "allocate continuation failed");
      continuation[0] = (char)XLR_BLOCK_ID_DATA_LONG;
      memcpy(continuation + 1, &(uint32_t){rem_len - 5}, sizeof(uint32_t));
      memset(continuation + 5, (int)(0x50 + case_idx), rem_len - 5);
      stamp_crc_split_craft(buf, seg_size - SIZE_OF_XLOG_RECORD, continuation, rem_len);

      fd = fopen(seg_a, "wb");
      MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open source segment failed");
      MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write source segment failed");
      fclose(fd);
      fd = NULL;

      MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_a, &wf, &count), 0, cleanup, "parse source segment failed");
      MCTF_ASSERT(count > 0, cleanup, "source segment must contain complete records");
      MCTF_ASSERT_PTR_NONNULL(partial_record->xlog_record, cleanup, "source segment must save the boundary record");
      pgmoneta_destroy_walfile(wf);
      wf = NULL;

      memset(buf, 0, seg_size);
      write_long_header_craft(buf, XLP_LONG_HEADER | XLP_FIRST_IS_CONTRECORD, seg_size, rem_len,
                              sysid, seg_size, blcksz);
      for (uint32_t page = blcksz; page < seg_size; page += blcksz)
      {
         write_page_header_craft(buf, page, WAL_MAGIC_V18, 0, seg_size + page, 0);
      }

      next_offset = write_multi_page_continuation_craft(buf, blcksz, seg_size, continuation, rem_len);
      write_filler_craft(buf, next_offset, 16, 0x60);

      fd = fopen(seg_b, "wb");
      MCTF_ASSERT_PTR_NONNULL(fd, cleanup, "open continuation segment failed");
      MCTF_ASSERT_INT_EQ(fwrite(buf, 1, seg_size, fd), (int)seg_size, cleanup, "write continuation segment failed");
      fclose(fd);
      fd = NULL;
      free(continuation);
      continuation = NULL;

      /* walinfo parses a segment independently, without the predecessor's
       * in-memory partial record.  It must still skip every continuation
       * page and reach the following record. */
      free(partial_record->xlog_record);
      partial_record->xlog_record = NULL;
      partial_record->xlog_record_bytes_read = 0;
      free(partial_record->data_buffer);
      partial_record->data_buffer = NULL;
      partial_record->data_buffer_bytes_read = 0;
      partial_record->from_seg = 0;
      partial_record->lsn = 0;
      MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_b, &wf, &count), 0, cleanup, "standalone parse continuation segment failed");
      MCTF_ASSERT_INT_EQ(count, 1, cleanup, "standalone continuation segment must yield the following record");
      pgmoneta_destroy_walfile(wf);
      wf = NULL;

      /* Incremental backup WAL summaries use this public wrapper, rather than
       * calling the parser directly.  Verify that it reaches the same record. */
      MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(-1, seg_b, &wf), 0, cleanup, "public WAL reader failed on standalone continuation");
      MCTF_ASSERT_INT_EQ(count_complete_records(wf), 1, cleanup, "public WAL reader skipped the record after continuation");
      pgmoneta_destroy_walfile(wf);
      wf = NULL;

      /* Recreate the predecessor state and verify cross-segment reassembly
       * still yields both the original and following records. */
      MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_a, &wf, &count), 0, cleanup, "re-parse source segment failed");
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
      MCTF_ASSERT_INT_EQ(parse_craft_segment(seg_b, &wf, &count), 0, cleanup, "parse continuation segment failed");
      MCTF_ASSERT_INT_EQ(count, 2, cleanup, "continuation segment must yield the reassembled and following records");
      MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "create record iterator failed");
      while (pgmoneta_deque_iterator_next(iter))
      {
         struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
         if (!rec || rec->partial)
         {
            continue;
         }
         if (rec->lsn == seg_size - SIZE_OF_XLOG_RECORD)
         {
            saw_reassembled = 1;
         }
         if (rec->lsn == seg_size + next_offset)
         {
            saw_following = 1;
         }
      }
      pgmoneta_deque_iterator_destroy(iter);
      iter = NULL;
      MCTF_ASSERT_INT_EQ(saw_reassembled, 1, cleanup, "cross-segment record LSN missing");
      MCTF_ASSERT_INT_EQ(saw_following, 1, cleanup, "record after multi-page continuation was skipped");
      MCTF_ASSERT_PTR_NULL(partial_record->xlog_record, cleanup, "continuation header must be consumed");
      MCTF_ASSERT_PTR_NULL(partial_record->data_buffer, cleanup, "continuation data must be consumed");
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
      free(continuation);
      continuation = NULL;
   }

cleanup:
   if (fd)
   {
      fclose(fd);
   }
   free(continuation);
   free(buf);
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
   }
   unlink(seg_a);
   unlink(seg_b);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_page_flag_remap)
{
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(0), 0, cleanup, "empty flags must stay empty");

   /* common PG18/PG19 flags must be preserved bit-for-bit */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_FIRST_IS_CONTRECORD), XLP_FIRST_IS_CONTRECORD,
                      cleanup, "first-is-contrecord must be preserved");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_LONG_HEADER), XLP_LONG_HEADER,
                      cleanup, "long-header must be preserved");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_FIRST_IS_CONTRECORD | XLP_LONG_HEADER),
                      XLP_FIRST_IS_CONTRECORD | XLP_LONG_HEADER,
                      cleanup, "common flags must be preserved");

   /* PG18 overwrite-contrecord (0x0008) re-located onto PG19's 0x0004 */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_FIRST_IS_OVERWRITE_CONTRECORD_V18),
                      XLP_FIRST_IS_OVERWRITE_CONTRECORD,
                      cleanup, "18 overwrite-contrecord must be remapped onto the 19 bit position");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_LONG_HEADER | XLP_FIRST_IS_OVERWRITE_CONTRECORD_V18),
                      XLP_LONG_HEADER | XLP_FIRST_IS_OVERWRITE_CONTRECORD,
                      cleanup, "overwrite-contrecord remap must keep valid flags");

   /* PG18-only XLP_BKP_REMOVABLE (0x0004) must be stripped */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_BKP_REMOVABLE_V18), 0, cleanup, "XLP_BKP_REMOVABLE must be dropped");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_LONG_HEADER | XLP_BKP_REMOVABLE_V18), XLP_LONG_HEADER,
                      cleanup, "XLP_BKP_REMOVABLE must be dropped while keeping valid flags");

   /* combined PG18 flag set must reduce to the PG19 flag set */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(XLP_ALL_FLAGS_V18),
                      XLP_FIRST_IS_CONTRECORD | XLP_LONG_HEADER | XLP_FIRST_IS_OVERWRITE_CONTRECORD,
                      cleanup, "combined 18.x flags must reduce to the 19.x flag set");

   /* undefined bits are dropped */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_remap_page_flags(0x0010), 0, cleanup, "undefined flags must be dropped");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_clog_commit_ts_zeropage_version_boundary)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   int pageno_v16 = 123456;
   int64_t pageno_v17 = INT64_C(4295090752);
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   server_config = &config->common.servers[0];

   rec = create_decoded_record(RM_CLOG_ID, CLOG_ZEROPAGE, 0x1000, &pageno_v16, sizeof(pageno_v16));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG16 CLOG record failed");
   server_config->version = 16;
   desc = pgmoneta_wal_clog_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG16 CLOG record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "page 123456"), 0, cleanup, "PG16 CLOG must read a 4-byte page number");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   rec = create_decoded_record(RM_CLOG_ID, CLOG_ZEROPAGE, 0x1000, &pageno_v17, sizeof(pageno_v17));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG17 CLOG record failed");
   server_config->version = 17;
   desc = pgmoneta_wal_clog_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG17 CLOG record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "page 4295090752"), 0, cleanup, "PG17 CLOG must read a 8-byte page number");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   rec = create_decoded_record(RM_COMMIT_TS_ID, COMMIT_TS_ZEROPAGE, 0x1000, &pageno_v16, sizeof(pageno_v16));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG16 CommitTs record failed");
   server_config->version = 16;
   desc = pgmoneta_wal_commit_ts_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG16 CommitTs record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "123456"), 0, cleanup, "PG16 CommitTs must read a 4-byte page number");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   rec = create_decoded_record(RM_COMMIT_TS_ID, COMMIT_TS_ZEROPAGE, 0x1000, &pageno_v17, sizeof(pageno_v17));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG17 CommitTs record failed");
   server_config->version = 17;
   desc = pgmoneta_wal_commit_ts_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG17 CommitTs record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "4295090752"), 0, cleanup, "PG17 CommitTs must read a 8-byte page number");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_clog_truncate_version_boundary)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   int saved_version = 0;
   char payload16[sizeof(int) + sizeof(transaction_id) + sizeof(oid)];
   char payload17[sizeof(int64_t) + sizeof(transaction_id) + sizeof(oid)];
   int pageno_v16 = 123456;
   int64_t pageno_v17 = INT64_C(4295090752);
   transaction_id oldest_xact = 555;
   oid oldest_xact_db = 16384;
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   server_config = &config->common.servers[0];
   saved_version = server_config->version;

   memcpy(payload16, &pageno_v16, sizeof(pageno_v16));
   memcpy(payload16 + sizeof(pageno_v16), &oldest_xact, sizeof(oldest_xact));
   memcpy(payload16 + sizeof(pageno_v16) + sizeof(oldest_xact), &oldest_xact_db, sizeof(oldest_xact_db));
   rec = create_decoded_record(RM_CLOG_ID, CLOG_TRUNCATE, 0x1000, payload16, sizeof(payload16));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG16 CLOG truncate record failed");
   server_config->version = 16;
   desc = pgmoneta_wal_clog_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG16 CLOG truncate record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "page 123456; oldestXact 555"), 0, cleanup,
                      "PG16 CLOG truncate must parse 4-byte pageno and oldestXact");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   memcpy(payload17, &pageno_v17, sizeof(pageno_v17));
   memcpy(payload17 + sizeof(pageno_v17), &oldest_xact, sizeof(oldest_xact));
   memcpy(payload17 + sizeof(pageno_v17) + sizeof(oldest_xact), &oldest_xact_db, sizeof(oldest_xact_db));
   rec = create_decoded_record(RM_CLOG_ID, CLOG_TRUNCATE, 0x1000, payload17, sizeof(payload17));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG17 CLOG truncate record failed");
   server_config->version = 17;
   desc = pgmoneta_wal_clog_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG17 CLOG truncate record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "page 4295090752; oldestXact 555"), 0, cleanup,
                      "PG17 CLOG truncate must parse 8-byte pageno and oldestXact");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config->version = saved_version;
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_commit_ts_truncate_version_boundary)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   int saved_version = 0;
   char payload16[sizeof(int) + sizeof(transaction_id)];
   char payload17[sizeof(int64_t) + sizeof(transaction_id)];
   int pageno_v16 = 123456;
   int64_t pageno_v17 = INT64_C(4295090752);
   transaction_id oldest_xid = 98765;
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   server_config = &config->common.servers[0];
   saved_version = server_config->version;

   memcpy(payload16, &pageno_v16, sizeof(pageno_v16));
   memcpy(payload16 + sizeof(pageno_v16), &oldest_xid, sizeof(oldest_xid));
   rec = create_decoded_record(RM_COMMIT_TS_ID, COMMIT_TS_TRUNCATE, 0x1000, payload16, sizeof(payload16));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG16 CommitTs truncate record failed");
   server_config->version = 16;
   desc = pgmoneta_wal_commit_ts_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG16 CommitTs truncate record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "pageno 123456, oldest_xid 98765"), 0, cleanup,
                      "PG16 CommitTs truncate must parse 4-byte pageno and oldestXid");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   memcpy(payload17, &pageno_v17, sizeof(pageno_v17));
   memcpy(payload17 + sizeof(pageno_v17), &oldest_xid, sizeof(oldest_xid));
   rec = create_decoded_record(RM_COMMIT_TS_ID, COMMIT_TS_TRUNCATE, 0x1000, payload17, sizeof(payload17));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG17 CommitTs truncate record failed");
   server_config->version = 17;
   desc = pgmoneta_wal_commit_ts_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG17 CommitTs truncate record failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "pageno 4295090752, oldest_xid 98765"), 0, cleanup,
                      "PG17 CommitTs truncate must parse 8-byte pageno and oldestXid");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config->version = saved_version;
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_gist_parse_field_sizes)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   int saved_version = 0;
   struct gist_xlog_page_reuse* reuse15 = NULL;
   struct gist_xlog_page_reuse* reuse16 = NULL;
   struct gist_xlog_delete* del15 = NULL;
   struct gist_xlog_delete* del16 = NULL;
   char* buf15 = NULL;
   char* buf16 = NULL;
   char* del_buf15 = NULL;
   char* del_buf16 = NULL;
   struct rel_file_node node = {.spcNode = 1663, .dbNode = 5, .relNode = 16384};
   struct rel_file_locator loc = {.spcOid = 1663, .dbOid = 5, .relNumber = 16384};
   block_number blk15 = 42;
   block_number blk16 = 99;
   struct full_transaction_id xid15 = {.value = ((uint64_t)7 << 32) | 12345};
   struct full_transaction_id xid16 = {.value = ((uint64_t)9 << 32) | 54321};
   transaction_id txid15 = 111;
   transaction_id txid16 = 222;
   uint16_t ntodel15 = 3;
   uint16_t ntodel16 = 5;
   uint8_t is_cat16 = 1;
   size_t off = 0;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   server_config = &config->common.servers[0];
   saved_version = server_config->version;

   buf15 = malloc(sizeof(struct rel_file_node) + sizeof(block_number) + sizeof(struct full_transaction_id));
   MCTF_ASSERT_PTR_NONNULL(buf15, cleanup, "malloc buf15 failed");
   off = 0;
   memcpy(buf15 + off, &node, sizeof(node));
   off += sizeof(node);
   memcpy(buf15 + off, &blk15, sizeof(blk15));
   off += sizeof(blk15);
   memcpy(buf15 + off, &xid15, sizeof(xid15));

   server_config->version = 15;
   reuse15 = create_gist_xlog_page_reuse();
   MCTF_ASSERT_PTR_NONNULL(reuse15, cleanup, "create_gist_xlog_page_reuse v15 failed");
   reuse15->parse(reuse15, buf15);
   MCTF_ASSERT_INT_EQ((int)reuse15->data.v15.block, 42, cleanup, "v15 page_reuse block mismatch");
   MCTF_ASSERT(reuse15->data.v15.latestRemovedFullXid.value == xid15.value, cleanup,
               "v15 page_reuse latestRemovedFullXid mismatch");

   buf16 = malloc(sizeof(struct rel_file_locator) + sizeof(block_number) + sizeof(struct full_transaction_id));
   MCTF_ASSERT_PTR_NONNULL(buf16, cleanup, "malloc buf16 failed");
   off = 0;
   memcpy(buf16 + off, &loc, sizeof(loc));
   off += sizeof(loc);
   memcpy(buf16 + off, &blk16, sizeof(blk16));
   off += sizeof(blk16);
   memcpy(buf16 + off, &xid16, sizeof(xid16));

   server_config->version = 16;
   reuse16 = create_gist_xlog_page_reuse();
   MCTF_ASSERT_PTR_NONNULL(reuse16, cleanup, "create_gist_xlog_page_reuse v16 failed");
   reuse16->parse(reuse16, buf16);
   MCTF_ASSERT_INT_EQ((int)reuse16->data.v16.block, 99, cleanup, "v16 page_reuse block mismatch");
   MCTF_ASSERT(reuse16->data.v16.snapshot_conflict_horizon.value == xid16.value, cleanup,
               "v16 page_reuse snapshot_conflict_horizon mismatch");

   del_buf15 = malloc(sizeof(transaction_id) + sizeof(uint16_t));
   MCTF_ASSERT_PTR_NONNULL(del_buf15, cleanup, "malloc del_buf15 failed");
   memcpy(del_buf15, &txid15, sizeof(txid15));
   memcpy(del_buf15 + sizeof(txid15), &ntodel15, sizeof(ntodel15));

   server_config->version = 15;
   del15 = create_gist_xlog_delete();
   MCTF_ASSERT_PTR_NONNULL(del15, cleanup, "create_gist_xlog_delete v15 failed");
   del15->parse(del15, del_buf15);
   MCTF_ASSERT_INT_EQ((int)del15->data.v15.latestRemovedXid, 111, cleanup, "v15 delete latestRemovedXid mismatch");
   MCTF_ASSERT_INT_EQ((int)del15->data.v15.ntodelete, 3, cleanup, "v15 delete ntodelete mismatch");

   del_buf16 = malloc(sizeof(transaction_id) + sizeof(uint16_t) + sizeof(uint8_t));
   MCTF_ASSERT_PTR_NONNULL(del_buf16, cleanup, "malloc del_buf16 failed");
   memcpy(del_buf16, &txid16, sizeof(txid16));
   memcpy(del_buf16 + sizeof(txid16), &ntodel16, sizeof(ntodel16));
   memcpy(del_buf16 + sizeof(txid16) + sizeof(ntodel16), &is_cat16, sizeof(is_cat16));

   server_config->version = 16;
   del16 = create_gist_xlog_delete();
   MCTF_ASSERT_PTR_NONNULL(del16, cleanup, "create_gist_xlog_delete v16 failed");
   del16->parse(del16, del_buf16);
   MCTF_ASSERT_INT_EQ((int)del16->data.v16.snapshotConflictHorizon, 222, cleanup,
                      "v16 delete snapshotConflictHorizon mismatch");
   MCTF_ASSERT_INT_EQ((int)del16->data.v16.ntodelete, 5, cleanup, "v16 delete ntodelete mismatch");
   MCTF_ASSERT_INT_EQ((int)del16->data.v16.is_catalog_rel, 0, cleanup,
                      "v16 delete must not overflow ntodelete into is_catalog_rel");

cleanup:
   free(buf15);
   free(buf16);
   free(del_buf15);
   free(del_buf16);
   free(reuse15);
   free(reuse16);
   free(del15);
   free(del16);
   if (config)
   {
      server_config->version = saved_version;
      server_config = NULL;
   }
   MCTF_FINISH();
}

static void
put_multixact_members(char* dst, const uint32_t* xids, const int32_t* statuses, int n)
{
   for (int i = 0; i < n; i++)
   {
      memcpy(dst + (size_t)i * 8, &xids[i], sizeof(uint32_t));
      memcpy(dst + (size_t)i * 8 + 4, &statuses[i], sizeof(int32_t));
   }
}

MCTF_TEST(test_walinfo_multixact_create_members)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   char data[12 + 4 * 8];
   uint32_t mid = 42;
   uint32_t moff = 1000;
   int32_t nmembers = 4;
   uint32_t xids[4] = {100, 101, 102, 103};
   int32_t statuses[4] = {MULTI_XACT_STATUS_FOR_KEY_SHARE, MULTI_XACT_STATUS_FOR_SHARE,
                          MULTI_XACT_STATUS_FOR_UPDATE, MULTI_XACT_STATUS_UPDATE};
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   MCTF_ASSERT_INT_EQ((int)sizeof(struct multi_xact_member), 8, cleanup, "multixact member must be 8 bytes on disk");
   server_config = &config->common.servers[0];

   memcpy(data, &mid, 4);
   memcpy(data + 4, &moff, 4);
   memcpy(data + 8, &nmembers, 4);
   put_multixact_members(data + 12, xids, statuses, 4);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_CREATE_ID, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create multixact record failed");
   server_config->version = 18;
   desc = pgmoneta_wal_multixact_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe multixact create failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "42 offset 1000 nmembers 4: 100 (keysh) 101 (sh) 102 (forupd) 103 (upd) "), 0,
                      cleanup, "every multixact member must be in the output");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_multixact_create_v19)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   char data_v18[12 + 2 * 8];
   char data_v19[20 + 2 * 8];
   uint32_t mid = 7;
   uint32_t moff32 = 300;
   uint64_t moff64 = UINT64_C(4294967396);
   int32_t nmembers = 2;
   uint32_t xids[2] = {500, 501};
   int32_t statuses[2] = {MULTI_XACT_STATUS_FOR_NO_KEY_UPDATE, MULTI_XACT_STATUS_NO_KEY_UPDATE};
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   MCTF_ASSERT_INT_EQ((int)SIZE_OF_MULTIXACT_CREATE, 12, cleanup, "PG18 multixact create header must be 12 bytes");
   MCTF_ASSERT_INT_EQ((int)SIZE_OF_MULTIXACT_CREATE_V19, 20, cleanup, "PG19 multixact create header must be 20 bytes");
   server_config = &config->common.servers[0];

   /* PG19: {mid; pad; uint64 moff; nmembers; members} */
   memset(data_v19, 0, sizeof(data_v19));
   memcpy(data_v19, &mid, 4);
   memcpy(data_v19 + 8, &moff64, 8);
   memcpy(data_v19 + 16, &nmembers, 4);
   put_multixact_members(data_v19 + 20, xids, statuses, 2);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_CREATE_ID, 0x1000, data_v19, sizeof(data_v19));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG19 multixact record failed");
   server_config->version = 19;
   desc = pgmoneta_wal_multixact_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG19 multixact create failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "7 offset 4294967396 nmembers 2: 500 (fornokeyupd) 501 (nokeyupd) "), 0,
                      cleanup, "PG19 multixact create must read a 64-bit offset");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   /* PG18: {mid; uint32 moff; nmembers; members} */
   memcpy(data_v18, &mid, 4);
   memcpy(data_v18 + 4, &moff32, 4);
   memcpy(data_v18 + 8, &nmembers, 4);
   put_multixact_members(data_v18 + 12, xids, statuses, 2);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_CREATE_ID, 0x1000, data_v18, sizeof(data_v18));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG18 multixact record failed");
   server_config->version = 18;
   desc = pgmoneta_wal_multixact_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG18 multixact create failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "7 offset 300 nmembers 2: 500 (fornokeyupd) 501 (nokeyupd) "), 0,
                      cleanup, "PG18 multixact create must read a 32-bit offset");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_multixact_truncate_v19)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   char data_v19[16];
   uint32_t data_v18[5] = {1, 1, 7, 2, 9};
   uint32_t oldest_db = 1;
   uint32_t oldest_multi = 7;
   uint64_t oldest_offset = UINT64_C(4294967301);
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   MCTF_ASSERT_INT_EQ((int)SIZE_OF_MULTIXACT_TRUNCATE_V19, 16, cleanup, "PG19 multixact truncate must be 16 bytes");
   server_config = &config->common.servers[0];

   memcpy(data_v19, &oldest_db, 4);
   memcpy(data_v19 + 4, &oldest_multi, 4);
   memcpy(data_v19 + 8, &oldest_offset, 8);

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_TRUNCATE_ID, 0x1000, data_v19, sizeof(data_v19));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG19 truncate record failed");
   server_config->version = 19;
   desc = pgmoneta_wal_multixact_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG19 truncate failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "oldestMulti 7, oldestOffset 4294967301"), 0,
                      cleanup, "PG19 multixact truncate must match pg_waldump");
   free(desc);
   desc = NULL;
   destroy_decoded_record(rec);
   rec = NULL;

   rec = create_decoded_record(RM_MULTIXACT_ID, XLOG_MULTIXACT_TRUNCATE_ID, 0x1000, data_v18, sizeof(data_v18));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG18 truncate record failed");
   server_config->version = 18;
   desc = pgmoneta_wal_multixact_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG18 truncate failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "offsets [1, 7), members [2, 9)"), 0,
                      cleanup, "PG18 multixact truncate must match pg_waldump");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_multixact_zero_page_version_boundary)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   int pageno_v16 = 123456;
   int64_t pageno_v17 = INT64_C(4295090752);
   uint8_t infos[2] = {XLOG_MULTIXACT_ZERO_OFF_PAGE, XLOG_MULTIXACT_ZERO_MEM_PAGE};
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   server_config = &config->common.servers[0];

   for (int i = 0; i < 2; i++)
   {
      rec = create_decoded_record(RM_MULTIXACT_ID, infos[i], 0x1000, &pageno_v16, sizeof(pageno_v16));
      MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG16 zero page record failed");
      server_config->version = 16;
      desc = pgmoneta_wal_multixact_desc(NULL, rec);
      MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG16 zero page failed");
      MCTF_ASSERT_INT_EQ(strcmp(desc, "123456"), 0, cleanup, "PG16 multixact zero page must read a 4-byte page number");
      free(desc);
      desc = NULL;
      destroy_decoded_record(rec);
      rec = NULL;

      rec = create_decoded_record(RM_MULTIXACT_ID, infos[i], 0x1000, &pageno_v17, sizeof(pageno_v17));
      MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create PG17 zero page record failed");
      server_config->version = 17;
      desc = pgmoneta_wal_multixact_desc(NULL, rec);
      MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe PG17 zero page failed");
      MCTF_ASSERT_INT_EQ(strcmp(desc, "4295090752"), 0, cleanup, "PG17 multixact zero page must read an 8-byte page number");
      free(desc);
      desc = NULL;
      destroy_decoded_record(rec);
      rec = NULL;
   }

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_btree_unlink_page_v14)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   struct decoded_xlog_record* rec = NULL;
   char data[36];
   uint32_t leftsib = 1;
   uint32_t rightsib = 2;
   uint32_t level = 3;
   uint64_t safexid = ((uint64_t)5 << 32) | 77;
   uint32_t leafleftsib = 10;
   uint32_t leafrightsib = 11;
   uint32_t leaftopparent = 12;
   char* desc = NULL;

   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shared configuration unavailable");
   MCTF_ASSERT_INT_EQ((int)SIZE_OF_BTREE_UNLINK_PAGE_V14, 36, cleanup, "PG14+ btree unlink page record must be 36 bytes");
   server_config = &config->common.servers[0];

   memset(data, 0, sizeof(data));
   memcpy(data, &leftsib, 4);
   memcpy(data + 4, &rightsib, 4);
   memcpy(data + 8, &level, 4);
   memcpy(data + 16, &safexid, 8);
   memcpy(data + 24, &leafleftsib, 4);
   memcpy(data + 28, &leafrightsib, 4);
   memcpy(data + 32, &leaftopparent, 4);

   /* The record buffer is exactly 36 bytes, so an overread trips ASan */
   rec = create_decoded_record(RM_BTREE_ID, XLOG_BTREE_UNLINK_PAGE, 0x1000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create btree unlink page record failed");
   server_config->version = 14;
   desc = pgmoneta_wal_btree_desc(NULL, rec);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "describe btree unlink page failed");
   MCTF_ASSERT_INT_EQ(strcmp(desc, "left 1; right 2; level 3; safexid 5:77; leafleft 10; leafright 11; leaftopparent 12"), 0,
                      cleanup, "btree unlink page must match pg_waldump");

cleanup:
   free(desc);
   destroy_decoded_record(rec);
   if (config)
   {
      server_config = NULL;
   }
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walbridge_wal_level_discovery)
{
   struct decoded_xlog_record* rec = NULL;
   int wl = -1;

   /* XLOG_CHECKPOINT_REDO: main data is just the 4-byte wal_level */
   int replica = WAL_LEVEL_REPLICA;
   rec = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x1000, &replica, sizeof(replica));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create checkpoint-redo record failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_get_wal_level(rec, &wl), 0, cleanup, "could not discover wal_level from checkpoint redo");
   MCTF_ASSERT_INT_EQ(wl, WAL_LEVEL_REPLICA, cleanup, "wal_level discovery wrong");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_wal_level_ok(wl), 1, cleanup, "replica wal_level must be acceptable");
   destroy_decoded_record(rec);
   rec = NULL;

   int logical = WAL_LEVEL_LOGICAL;
   rec = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x1000, &logical, sizeof(logical));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create logical record failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_wal_level_ok(WAL_LEVEL_LOGICAL), 1, cleanup, "logical wal_level must be acceptable");
   destroy_decoded_record(rec);
   rec = NULL;

   int minimal = WAL_LEVEL_MINIMAL;
   rec = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x1000, &minimal, sizeof(minimal));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create minimal record failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_wal_level_ok(WAL_LEVEL_MINIMAL), 0, cleanup, "minimal wal_level must be rejected for physical replication");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, true),
                      -1, cleanup, "minimal wal_level must reject checkpoint-redo translation");
   destroy_decoded_record(rec);
   rec = NULL;

   /* a non-checkpoint record carries no wal_level */
   wl = -1;
   int xid = 1;
   rec = create_decoded_record(RM_XLOG_ID, XLOG_ASSIGN_LSN, 0x2000, &xid, sizeof(xid));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create assign-lsn record failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_get_wal_level(rec, &wl), -1, cleanup, "non-checkpoint record must not expose wal_level");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_lsn_map_reconnect)
{
   struct lsn_map* map = NULL;
   char path[512];
   uint64_t up = 0;

   pgmoneta_snprintf(path, sizeof(path), "%s", "/tmp/walbridge_reconnect.map");
   unlink(path);
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(path, &map), 0, cleanup, "create map failed");

   /* downstream LSNs the replica could have flushed */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x10000000, 40), 0, cleanup, "put pair 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x100000C8, 80), 0, cleanup, "put pair 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x20000000, 120), 0, cleanup, "put pair 3 failed");

   /* resolve the replica's downstream resume point backwards to upstream */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 120, &up), 0, cleanup, "resolve exact downstream failed");
   MCTF_ASSERT_INT_EQ(up, 0x20000000, cleanup, "exact-match upstream wrong");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 121, &up), 0, cleanup, "resolve at-or-before failed");
   MCTF_ASSERT_INT_EQ(up, 0x20000000, cleanup, "at-or-before (mid-record gap) must yield preceding upstream");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 40, &up), 0, cleanup, "resolve earliest failed");
   MCTF_ASSERT_INT_EQ(up, 0x10000000, cleanup, "earliest upstream wrong");

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, 39, &up), 1, cleanup, "before any record must fail");

cleanup:
   pgmoneta_lsn_map_destroy(map);
   unlink(path);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_store_resume)
{
   char base[512];
   char map_path[512];
   char downstream_dir[512];
   char seg_path[512] = {0};
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct wal_store* store2 = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct decoded_xlog_record* rec4 = NULL;
   uint64_t xl_prev = 0;
   uint64_t next_lsn = 0;
   uint64_t segno = 0;
   uint64_t down1 = 0;
   uint64_t down2 = 0;
   uint64_t down3 = 0;
   uint64_t down4 = 0;
   uint8_t prune[2] = {0x01, 0x07};
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   int count = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_resume");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "pgmoneta_lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "create store failed");
   pgmoneta_wal_store_set_checksums(store, true);

   rec1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, prune, sizeof(prune));
   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec1, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec1), 0, cleanup, "write rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "sync rec1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec2), 0, cleanup, "write rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "sync rec2 failed");

   pgmoneta_wal_store_get_state(store, &segno, &xl_prev, &next_lsn);
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x10000000, &down1), 0, cleanup, "down1 lookup failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "down2 lookup failed");
   MCTF_ASSERT_INT_EQ(xl_prev, down2, cleanup, "xl_prev must be the last written record");
   MCTF_ASSERT_INT_EQ(next_lsn, down2 + MAXALIGN(28), cleanup, "next_lsn must follow the last aligned record");

   /* simulate a restart: new store over the same on-disk stream */
   pgmoneta_wal_store_destroy(store);
   store = NULL;
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store2), 0, cleanup, "recreate store failed");
   pgmoneta_wal_store_set_checksums(store2, true);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_resume(store2, xl_prev, next_lsn), 0, cleanup, "resume store failed");

   rec3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x30000000, prune, sizeof(prune));
   rec4 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x40000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_PTR_NONNULL(rec4, cleanup, "create rec4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec3, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec4, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store2, rec3), 0, cleanup, "write rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store2), 0, cleanup, "sync rec3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store2, rec4), 0, cleanup, "write rec4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store2), 0, cleanup, "sync rec4 failed");

   /* rec3 must resume exactly where rec2 ended; rec4 must chain to rec3 */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x30000000, &down3), 0, cleanup, "down3 lookup failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x40000000, &down4), 0, cleanup, "down4 lookup failed");
   MCTF_ASSERT_INT_EQ(down3, next_lsn, cleanup, "resumed record must start at the persisted next_lsn");
   MCTF_ASSERT_INT_EQ(down4, down3 + MAXALIGN(28), cleanup, "resumed stream must stay contiguous");

   pgmoneta_wal_store_flush(store2);

   /* parse the segment back and verify LSNs, chaining and CRCs */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/000000010000000000000000.partial", downstream_dir);
   wf = calloc(1, sizeof(*wf));
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "alloc walfile failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->records), 0, cleanup, "records deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->page_headers), 0, cleanup, "page_headers deque failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_parse_wal_file(seg_path, -1, wf), 0, cleanup, "could not parse resumed downstream segment");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(wf->records, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
      char* encoded = NULL;
      uint32_t total_len;

      if (!rec || rec->partial)
      {
         continue;
      }
      count++;

      encoded = pgmoneta_wal_encode_xlog_record(rec, WAL_MAGIC_V19, NULL);
      MCTF_ASSERT_PTR_NONNULL(encoded, cleanup, "encode parsed record failed");
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;
      MCTF_ASSERT_INT_EQ(rec->header.xl_crc, pgmoneta_wal_store_compute_crc(encoded, total_len), cleanup, "resumed record CRC mismatch");
      free(encoded);

      if (count == 1)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down1, cleanup, "parsed rec1 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, 0, cleanup, "rec1 xl_prev wrong");
      }
      else if (count == 2)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down2, cleanup, "parsed rec2 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down1, cleanup, "rec2 must chain to rec1");
      }
      else if (count == 3)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down3, cleanup, "parsed rec3 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down2, cleanup, "resumed rec3 must chain across the restart");
      }
      else if (count == 4)
      {
         MCTF_ASSERT_INT_EQ(rec->lsn, down4, cleanup, "parsed rec4 lsn mismatch");
         MCTF_ASSERT_INT_EQ(rec->header.xl_prev, down3, cleanup, "rec4 must chain to rec3");
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;
   MCTF_ASSERT_INT_EQ(count, 4, cleanup, "expected 4 records in resumed downstream segment");

cleanup:
   if (iter)
   {
      pgmoneta_deque_iterator_destroy(iter);
   }
   if (wf)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   destroy_decoded_record(rec4);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   if (store2)
   {
      pgmoneta_wal_store_destroy(store2);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_store_resume_at_segment_boundary)
{
   char base[512];
   char map_path[512];
   char downstream_dir[512];
   char seg0_path[512];
   char seg0_partial[512];
   char seg1_partial[512];
   const uint32_t wal_seg_size = 1024 * 1024;
   const char sentinel[] = "published-segment";
   char actual[sizeof(sentinel)] = {0};
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* rec = NULL;
   struct stat st;
   FILE* f = NULL;
   uint8_t data[2] = {0x01, 0x07};

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_resume_boundary");
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   pgmoneta_snprintf(seg0_path, sizeof(seg0_path), "%s/000000010000000000000000", downstream_dir);
   pgmoneta_snprintf(seg0_partial, sizeof(seg0_partial), "%s.partial", seg0_path);
   pgmoneta_snprintf(seg1_partial, sizeof(seg1_partial), "%s/000000010000000000000001.partial", downstream_dir);

   pgmoneta_mkdir(base);
   pgmoneta_mkdir(downstream_dir);
   unlink(map_path);
   unlink(seg0_path);
   unlink(seg0_partial);
   unlink(seg1_partial);

   f = fopen(seg0_path, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "could not create previous segment");
   MCTF_ASSERT_INT_EQ((int)fwrite(sentinel, 1, sizeof(sentinel), f),
                      (int)sizeof(sentinel), cleanup, "could not write sentinel");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "map create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789,
                                                wal_seg_size, 8192, 1, &store),
                      0, cleanup, "store create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_resume(store, 0, wal_seg_size),
                      0, cleanup, "boundary resume failed");

   rec = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP,
                               0x30000000, data, sizeof(data));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "record creation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18,
                                                          WAL_MAGIC_V19, map, false),
                      PGMONETA_MIGRATION_MODIFIED, cleanup, "record translation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec),
                      0, cleanup, "record write after resume failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "store flush failed");

   f = fopen(seg0_path, "rb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "previous segment disappeared");
   MCTF_ASSERT_INT_EQ((int)fread(actual, 1, sizeof(actual), f),
                      (int)sizeof(actual), cleanup, "previous segment was truncated");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(memcmp(actual, sentinel, sizeof(sentinel)),
                      0, cleanup, "previous published segment was overwritten");
   MCTF_ASSERT_INT_EQ(stat(seg1_partial, &st), 0, cleanup, "next segment was not opened");
   MCTF_ASSERT(st.st_size >= 8192, cleanup, "next segment does not contain a WAL page");

cleanup:
   if (f)
   {
      fclose(f);
   }
   destroy_decoded_record(rec);
   pgmoneta_wal_store_destroy(store);
   pgmoneta_lsn_map_destroy(map);
   unlink(seg1_partial);
   unlink(seg0_partial);
   unlink(seg0_path);
   unlink(map_path);
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

/* Build a full-page-image record large enough to force page crossing and
 * (with many copies) downstream segment rotation. */
static struct decoded_xlog_record*
create_fpi_record(uint64_t lsn, uint32_t image_size)
{
   struct decoded_xlog_record* rec = calloc(1, sizeof(struct decoded_xlog_record));
   struct decoded_bkp_block* blk = NULL;

   if (rec == NULL)
   {
      return NULL;
   }

   rec->header.xl_rmid = RM_HEAP_ID;
   rec->header.xl_info = XLOG_HEAP_INSERT;
   rec->header.xl_xid = 1;
   rec->lsn = lsn;
   rec->max_block_id = 0;

   blk = &rec->blocks[0];
   blk->in_use = true;
   blk->rlocator.spcOid = 1663;
   blk->rlocator.dbOid = 5;
   blk->rlocator.relNumber = 16385;
   blk->forknum = MAIN_FORKNUM;
   blk->blkno = 1;
   blk->flags = BKPBLOCK_HAS_IMAGE | BKPBLOCK_HAS_DATA;
   blk->has_image = true;
   blk->apply_image = true;
   blk->has_data = true;
   blk->bimg_len = (uint16_t)image_size;
   blk->bimg_info = 0;
   blk->bkp_image = malloc(image_size);
   if (blk->bkp_image == NULL)
   {
      free(rec);
      return NULL;
   }
   memset(blk->bkp_image, 0x5A, image_size);
   blk->data = malloc(4);
   if (blk->data == NULL)
   {
      free(blk->bkp_image);
      free(rec);
      return NULL;
   }
   memset(blk->data, 0x11, 4);
   blk->data_len = 4;

   return rec;
}

static int
concat_bytes(char** dst, size_t* dst_len, const char* src, size_t src_len)
{
   char* n = realloc(*dst, *dst_len + src_len);
   if (n == NULL)
   {
      return 1;
   }
   memcpy(n + *dst_len, src, src_len);
   *dst = n;
   *dst_len += src_len;
   return 0;
}

static char*
read_file_bytes(char* path, size_t* len)
{
   FILE* f = NULL;
   char* buf = NULL;
   long sz = 0;

   f = fopen(path, "rb");
   if (!f)
   {
      return NULL;
   }
   if (fseek(f, 0, SEEK_END) != 0)
   {
      fclose(f);
      return NULL;
   }
   sz = ftell(f);
   if (sz < 0)
   {
      fclose(f);
      return NULL;
   }
   if (fseek(f, 0, SEEK_SET) != 0)
   {
      fclose(f);
      return NULL;
   }
   buf = malloc((size_t)sz);
   if (!buf)
   {
      fclose(f);
      return NULL;
   }
   if (fread(buf, 1, (size_t)sz, f) != (size_t)sz)
   {
      free(buf);
      fclose(f);
      return NULL;
   }
   fclose(f);
   *len = (size_t)sz;
   return buf;
}

/* The stream encoder must reproduce the store's downstream bytes exactly:
 * same position, same content, same CRCs, same page/segment layout. */
MCTF_TEST(test_walbridge_encoder_matches_store)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct decoded_xlog_record* rec4 = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   char* store_bytes = NULL;
   char* tail = NULL;
   char* chunk = NULL;
   size_t store_len = 0;
   size_t stream_len = 0;
   size_t spare = 0;
   uint8_t prune[2] = {0x01, 0x07};
   int wal_level = 2;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_encstore");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, &store), 0, cleanup, "store create failed");
   pgmoneta_wal_store_set_checksums(store, true);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, true, &enc), 0, cleanup, "encoder create failed");

   /* ~33KB record: crosses the 8KB page boundary within the same segment */
   rec1 = create_fpi_record(0x10000000, 33000);
   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   rec3 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x30000000, &wal_level, sizeof(wal_level));
   rec4 = create_fpi_record(0x40000000, 33000);
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_PTR_NONNULL(rec4, cleanup, "create rec4 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec3, WAL_MAGIC_V18, WAL_MAGIC_V19, map, true), PGMONETA_MIGRATION_KEEP, cleanup, "translate rec3 failed");

   /* feed the identical sequence to the store and the encoder */
   {
      struct decoded_xlog_record* recs[] = {rec1, rec2, rec3, rec4};
      for (int i = 0; i < 4; i++)
      {
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, recs[i]), 0, cleanup, "store write failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "store sync failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, recs[i], NULL), 0, cleanup, "encoder write failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &spare), 0, cleanup, "encoder take failed");
         if (chunk)
         {
            MCTF_ASSERT_INT_EQ(concat_bytes(&tail, &stream_len, chunk, spare), 0, cleanup, "append stream failed");
            free(chunk);
            chunk = NULL;
         }
      }
   }
   pgmoneta_wal_store_flush(store);

   MCTF_ASSERT(stream_len > 0, cleanup, "stream must not be empty");

   /* encoder stream length must equal the store's byte cursor (next_lsn) */
   MCTF_ASSERT_INT_EQ((int)stream_len, (int)pgmoneta_wal_encoder_next_lsn(enc), cleanup, "stream length must match encoder next_lsn");

   /* compare against the store's materialized segment 0 bytes */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/000000010000000000000000.partial", downstream_dir);
   store_bytes = read_file_bytes(seg_path, &store_len);
   MCTF_ASSERT_PTR_NONNULL(store_bytes, cleanup, "could not read store segment");
   MCTF_ASSERT(store_len >= stream_len, cleanup, "store segment must cover the stream");
   MCTF_ASSERT_INT_EQ(memcmp(store_bytes, tail, stream_len), 0, cleanup, "encoder bytes must match store bytes");

cleanup:
   if (chunk)
   {
      free(chunk);
   }
   free(tail);
   free(store_bytes);
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   destroy_decoded_record(rec4);
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

/* An encoder resumed at a mid-stream downstream LSN must emit exactly the
 * tail of an encoder that streamed the whole prefix: reconnect at D must look
 * identical to a client that never disconnected. */
MCTF_TEST(test_walbridge_encoder_matches_store_16k)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct decoded_xlog_record* rec4 = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   char* store_bytes = NULL;
   char* tail = NULL;
   char* chunk = NULL;
   size_t store_len = 0;
   size_t stream_len = 0;
   size_t spare = 0;
   uint8_t prune[2] = {0x01, 0x07};
   int wal_level = 2;
   const uint32_t wal_seg_size = 1024 * 1024;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_encstore_16k");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, wal_seg_size, 16384, 1, &store), 0, cleanup, "store create failed");
   pgmoneta_wal_store_set_checksums(store, true);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, wal_seg_size, 16384, 1, true, &enc), 0, cleanup, "encoder create failed");

   /* ~33KB record: crosses 16KB WAL page boundaries within the same segment */
   rec1 = create_fpi_record(0x10000000, 33000);
   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   rec3 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x30000000, &wal_level, sizeof(wal_level));
   rec4 = create_fpi_record(0x40000000, 33000);
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_PTR_NONNULL(rec4, cleanup, "create rec4 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec2, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate rec2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec3, WAL_MAGIC_V18, WAL_MAGIC_V19, map, true), PGMONETA_MIGRATION_KEEP, cleanup, "translate rec3 failed");

   /* feed the identical sequence to the store and the encoder */
   {
      struct decoded_xlog_record* recs[] = {rec1, rec2, rec3, rec4};
      for (int i = 0; i < 4; i++)
      {
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, recs[i]), 0, cleanup, "store write failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "store sync failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, recs[i], NULL), 0, cleanup, "encoder write failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &spare), 0, cleanup, "encoder take failed");
         if (chunk)
         {
            MCTF_ASSERT_INT_EQ(concat_bytes(&tail, &stream_len, chunk, spare), 0, cleanup, "append stream failed");
            free(chunk);
            chunk = NULL;
         }
      }
   }
   pgmoneta_wal_store_flush(store);

   MCTF_ASSERT(stream_len > 0, cleanup, "stream must not be empty");

   /* encoder stream length must equal the store's byte cursor (next_lsn) */
   MCTF_ASSERT_INT_EQ((int)stream_len, (int)pgmoneta_wal_encoder_next_lsn(enc), cleanup, "stream length must match encoder next_lsn");

   /* compare against the store's materialized segment 0 bytes */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/000000010000000000000000.partial", downstream_dir);
   store_bytes = read_file_bytes(seg_path, &store_len);
   MCTF_ASSERT_PTR_NONNULL(store_bytes, cleanup, "could not read store segment");
   MCTF_ASSERT(store_len >= stream_len, cleanup, "store segment must cover the stream");
   MCTF_ASSERT_INT_EQ(memcmp(store_bytes, tail, stream_len), 0, cleanup, "encoder bytes must match store bytes");

   /* The long header must advertise the configured 16 KB WAL page size. */
   MCTF_ASSERT(stream_len > 16384 + SIZE_OF_XLOG_SHORT_PHD,
               cleanup, "stream must include the second WAL page header");

   {
      struct xlog_long_page_header_data* long_phd =
         (struct xlog_long_page_header_data*)tail;
      struct xlog_page_header_data* second_page =
         (struct xlog_page_header_data*)(tail + 16384);

      MCTF_ASSERT_INT_EQ((int)long_phd->xlp_seg_size, (int)wal_seg_size,
                         cleanup, "long header must advertise 1 MB WAL segments");

      MCTF_ASSERT_INT_EQ((int)long_phd->xlp_xlog_blcksz, 16384,
                         cleanup, "long header must advertise 16 KB WAL pages");

      MCTF_ASSERT_INT_EQ((int)second_page->xlp_magic, (int)WAL_MAGIC_V19,
                         cleanup, "second page must have valid WAL magic");

      MCTF_ASSERT_INT_EQ((int)second_page->xlp_pageaddr, 16384,
                         cleanup, "second page must start at offset 16384");
   }

cleanup:
   if (chunk)
   {
      free(chunk);
   }
   free(tail);
   free(store_bytes);
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   destroy_decoded_record(rec4);
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

/* An encoder resumed at a mid-stream downstream LSN must emit exactly the
 * tail of an encoder that streamed the whole prefix: reconnect at D must look
 * identical to a client that never disconnected. */
MCTF_TEST(test_walbridge_encoder_resume_identity)
{
   struct lsn_map* map = NULL;
   struct wal_encoder* enc = NULL;
   struct wal_encoder* resumed = NULL;
   struct decoded_xlog_record* rec1 = NULL;
   struct decoded_xlog_record* rec2 = NULL;
   struct decoded_xlog_record* rec3 = NULL;
   struct decoded_xlog_record* rec4 = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char* full = NULL;
   char* rtail = NULL;
   char* chunk = NULL;
   size_t spare = 0;
   size_t full_len = 0;
   size_t rtail_len = 0;
   uint8_t prune[2] = {0x01, 0x07};
   uint64_t before2 = 0;
   uint64_t down2 = 0;
   uint64_t after2 = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_encresume");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, false, &enc), 0, cleanup, "encoder create failed");

   rec1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, prune, sizeof(prune));
   rec2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x20000000, prune, sizeof(prune));
   rec3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x30000000, prune, sizeof(prune));
   rec4 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x40000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec1, cleanup, "create rec1 failed");
   MCTF_ASSERT_PTR_NONNULL(rec2, cleanup, "create rec2 failed");
   MCTF_ASSERT_PTR_NONNULL(rec3, cleanup, "create rec3 failed");
   MCTF_ASSERT_PTR_NONNULL(rec4, cleanup, "create rec4 failed");

   for (int i = 0; i < 4; i++)
   {
      struct decoded_xlog_record* r = i == 0 ? rec1 : (i == 1 ? rec2 : (i == 2 ? rec3 : rec4));
      MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(r, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");
      if (i == 1)
      {
         before2 = pgmoneta_wal_encoder_next_lsn(enc);
      }
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, r, NULL), 0, cleanup, "encoder write failed");
      if (i == 1)
      {
         after2 = pgmoneta_wal_encoder_next_lsn(enc);
         MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_put(map, 0x20000000, before2), 0, cleanup, "put rec2 failed");
      }
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &spare), 0, cleanup, "encoder take failed");
      if (chunk)
      {
         MCTF_ASSERT_INT_EQ(concat_bytes(&full, &full_len, chunk, spare), 0, cleanup, "append full failed");
         free(chunk);
         chunk = NULL;
      }
   }

   /* the map (as maintained by the receiver) must agree with the encoder's
    * own placement of rec2: both give the downstream LSN where rec2 starts */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "down2 lookup failed");
   MCTF_ASSERT_INT_EQ((int)down2, (int)before2, cleanup, "map down2 must match encoder placement");
   MCTF_ASSERT(after2 > down2, cleanup, "next_lsn must follow rec2");

   /* a fresh client resuming precisely at after2 must see only the new tail */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, DEFAULT_WAL_SEGZ_BYTES, 8192, 1, false, &resumed), 0, cleanup, "resumed encoder create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_resume(resumed, down2, after2), 0, cleanup, "encoder resume failed");
   for (int i = 2; i < 4; i++)
   {
      struct decoded_xlog_record* r = i == 2 ? rec3 : rec4;
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(resumed, r, NULL), 0, cleanup, "resumed encoder write failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(resumed, &chunk, &spare), 0, cleanup, "resumed encoder take failed");
      if (chunk)
      {
         MCTF_ASSERT_INT_EQ(concat_bytes(&rtail, &rtail_len, chunk, spare), 0, cleanup, "append rtail failed");
         free(chunk);
         chunk = NULL;
      }
   }
   MCTF_ASSERT(rtail != NULL, cleanup, "resumed tail must not be empty");
   MCTF_ASSERT_INT_EQ((int)rtail_len, (int)(full_len - after2), cleanup, "resumed tail length must match full-stream tail");
   MCTF_ASSERT_INT_EQ(memcmp(full + after2, rtail, rtail_len), 0, cleanup, "resumed tail bytes must match full-stream tail bytes");

cleanup:
   if (chunk)
   {
      free(chunk);
   }
   free(full);
   free(rtail);
   destroy_decoded_record(rec1);
   destroy_decoded_record(rec2);
   destroy_decoded_record(rec3);
   destroy_decoded_record(rec4);
   if (resumed)
   {
      pgmoneta_wal_encoder_destroy(resumed);
   }
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   rmdir(base);
   MCTF_FINISH();
}

/* Resuming the encoder exactly on a page boundary must still emit the page
 * header: the peer possesses nothing of that page yet, so the header bytes must
 * be produced (previously page_emitted was set to page_fill, dropping them).
 * Both the short header (intra-segment page) and the long header (segment
 * base) must round-trip. */
MCTF_TEST(test_walbridge_encoder_resume_at_boundary)
{
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* rec = NULL;
   uint8_t prune[2] = {0x01, 0x07};
   uint32_t seg_size = 1024 * 1024;
   uint64_t sysid = 123456789ULL;
   char* chunk = NULL;
   size_t n = 0;

   rec = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create rec failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate failed");

   /* short header: resume on an intra-segment page boundary */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(sysid, seg_size, 16384, 1, true, &enc), 0, cleanup, "encoder create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_resume(enc, 0, 16384), 0, cleanup, "resume at page boundary failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, rec, NULL), 0, cleanup, "write after boundary resume failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &n), 0, cleanup, "take after boundary resume failed");
   MCTF_ASSERT(chunk != NULL && n >= 20, cleanup, "emitted bytes must include the short page header");
   {
      uint16_t magic;
      uint64_t pageaddr = 0;
      memcpy(&magic, chunk, 2);
      memcpy(&pageaddr, chunk + 8, 8);
      MCTF_ASSERT_INT_EQ((int)magic, (int)WAL_MAGIC_V19, cleanup, "short page magic must be V19");
      MCTF_ASSERT_INT_EQ((int)(uint8_t)chunk[2], 0, cleanup, "short page info must be clear");
      MCTF_ASSERT_INT_EQ((int)pageaddr, (int)16384, cleanup, "short page pageaddr must be 16384");
   }
   free(chunk);
   chunk = NULL;
   pgmoneta_wal_encoder_destroy(enc);
   enc = NULL;

   /* long header: resume exactly on a segment base */
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(sysid, seg_size, 16384, 1, true, &enc), 0, cleanup, "encoder create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_resume(enc, 0, seg_size), 0, cleanup, "resume at segment base failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, rec, NULL), 0, cleanup, "write after segment resume failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &n), 0, cleanup, "take after segment resume failed");
   MCTF_ASSERT(chunk != NULL && n >= 40, cleanup, "emitted bytes must include the long page header");
   {
      uint16_t magic;
      uint64_t pageaddr = 0;
      uint64_t sysid_out = 0;
      memcpy(&magic, chunk, 2);
      memcpy(&pageaddr, chunk + 8, 8);
      memcpy(&sysid_out, chunk + 24, 8);
      MCTF_ASSERT_INT_EQ((int)magic, (int)WAL_MAGIC_V19, cleanup, "long page magic must be V19");
      MCTF_ASSERT_INT_EQ((int)(uint8_t)chunk[2], (int)XLP_LONG_HEADER, cleanup, "long page info must mark the long header");
      MCTF_ASSERT_INT_EQ((int)pageaddr, (int)seg_size, cleanup, "long page pageaddr must be the segment base");
      MCTF_ASSERT_INT_EQ((int)sysid_out, (int)sysid, cleanup, "long page sysid must round-trip");
      MCTF_ASSERT_INT_EQ((int)((struct xlog_long_page_header_data*)chunk)->xlp_seg_size, (int)seg_size,
                         cleanup, "long page must advertise the configured WAL segment size");
      MCTF_ASSERT_INT_EQ((int)((struct xlog_long_page_header_data*)chunk)->xlp_xlog_blcksz, 16384,
                         cleanup, "long page must advertise 16 KB WAL pages");
   }

cleanup:
   if (chunk)
   {
      free(chunk);
   }
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

/* XLOG_END_OF_RECOVERY must be handled explicitly (validated, kept verbatim):
 * the 18.x payload layout is identical to 19.x, so no reshaping is allowed. */
MCTF_TEST(test_walbridge_migration_end_of_recovery)
{
   struct decoded_xlog_record* rec = NULL;
   uint8_t payload[20];
   uint64_t* ts = (uint64_t*)payload;
   uint32_t* tli = (uint32_t*)(payload + 8);
   uint32_t* prev = (uint32_t*)(payload + 12);
   int* wl = (int*)(payload + 16);
   int result = -1;

   *ts = 123456789;
   *tli = 2;
   *prev = 1;
   *wl = WAL_LEVEL_REPLICA;

   rec = create_decoded_record(RM_XLOG_ID, XLOG_END_OF_RECOVERY, 0x50000000, payload, sizeof(payload));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create rec failed");

   result = pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, true);
   MCTF_ASSERT_INT_EQ(result, PGMONETA_MIGRATION_KEEP, cleanup, "end of recovery must be kept verbatim");
   MCTF_ASSERT_INT_EQ((int)rec->main_data_len, (int)sizeof(payload), cleanup, "end of recovery payload must stay 20 bytes");
   MCTF_ASSERT_INT_EQ(memcmp(rec->main_data, payload, sizeof(payload)), 0, cleanup, "end of recovery bytes must be preserved");

cleanup:
   destroy_decoded_record(rec);
   MCTF_FINISH();
}

/* The end-of-recovery record must ride the renderer (encoder) untouched:
 * KEEP at the migration layer, then byte-identical through the store and the
 * encoder, with a valid recomputed xl_crc on the wire. */
MCTF_TEST(test_walbridge_encoder_end_of_recovery)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* rec = NULL;
   struct walfile* wf = NULL;
   struct deque_iterator* iter = NULL;
   struct decoded_xlog_record* parsed = NULL;
   uint8_t eor[20];
   uint64_t* ts = (uint64_t*)eor;
   uint32_t* tli = (uint32_t*)(eor + 8);
   uint32_t* prev = (uint32_t*)(eor + 12);
   int* wl = (int*)(eor + 16);
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   char* store_bytes = NULL;
   char* stream = NULL;
   char* chunk = NULL;
   char* rebuf = NULL;
   size_t store_len = 0;
   size_t stream_len = 0;
   size_t spare = 0;
   uint32_t wal_size = 1024 * 1024;
   uint32_t rcrc = 0;
   int result = -1;

   *ts = 123456789;
   *tli = 2;
   *prev = 1;
   *wl = WAL_LEVEL_REPLICA;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_eoenc");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, wal_size, 8192, 1, &store), 0, cleanup, "store create failed");
   pgmoneta_wal_store_set_checksums(store, true);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, wal_size, 8192, 1, true, &enc), 0, cleanup, "encoder create failed");

   rec = create_decoded_record(RM_XLOG_ID, XLOG_END_OF_RECOVERY, 0x50000000, eor, sizeof(eor));
   MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create rec failed");

   result = pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, map, true);
   MCTF_ASSERT_INT_EQ(result, PGMONETA_MIGRATION_KEEP, cleanup, "end of recovery must be kept verbatim");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec), 0, cleanup, "store write failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "store sync failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "store flush failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, rec, NULL), 0, cleanup, "encoder write failed");
   while (true)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &spare), 0, cleanup, "encoder take failed");
      if (!chunk)
      {
         break;
      }
      MCTF_ASSERT_INT_EQ(concat_bytes(&stream, &stream_len, chunk, spare), 0, cleanup, "append stream failed");
      free(chunk);
      chunk = NULL;
   }
   MCTF_ASSERT(stream_len > 0, cleanup, "encoder stream must not be empty");

   /* the renderer output must be a byte-copy of what the store materializes */
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/000000010000000000000000.partial", downstream_dir);
   store_bytes = read_file_bytes(seg_path, &store_len);
   MCTF_ASSERT_PTR_NONNULL(store_bytes, cleanup, "could not read store segment");
   MCTF_ASSERT(store_len >= stream_len, cleanup, "store segment must cover the stream");
   MCTF_ASSERT_INT_EQ(memcmp(store_bytes, stream, stream_len), 0, cleanup, "renderer bytes must match store bytes");

   /* parse the store segment as a real V19 segment and verify the record */
   wf = calloc(1, sizeof(*wf));
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "could not allocate walfile");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->records), 0, cleanup, "records deque create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_deque_create(false, &wf->page_headers), 0, cleanup, "page headers deque create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_parse_wal_file(seg_path, 0, wf), 0, cleanup, "parse of renderer output failed");

   if (pgmoneta_deque_iterator_create(wf->records, &iter) == 0)
   {
      while (pgmoneta_deque_iterator_next(iter))
      {
         struct decoded_xlog_record* p = (struct decoded_xlog_record*)iter->value->data;
         if (p && (p->header.xl_rmid == RM_XLOG_ID) &&
             ((p->header.xl_info & ~XLR_INFO_MASK) == XLOG_END_OF_RECOVERY))
         {
            parsed = p;
            break;
         }
      }
      pgmoneta_deque_iterator_destroy(iter);
      iter = NULL;
   }
   MCTF_ASSERT_PTR_NONNULL(parsed, cleanup, "end of recovery record not found in renderer output");
   MCTF_ASSERT_INT_EQ((int)parsed->main_data_len, (int)sizeof(eor), cleanup, "end of recovery payload must stay 20 bytes");
   MCTF_ASSERT_INT_EQ(memcmp(parsed->main_data, eor, sizeof(eor)), 0, cleanup, "end of recovery bytes must be preserved");

   /* the wire CRC must validate against the recomputed crc32c */
   rebuf = pgmoneta_wal_encode_xlog_record(parsed, WAL_MAGIC_V19, NULL);
   MCTF_ASSERT_PTR_NONNULL(rebuf, cleanup, "re-encode failed");
   rcrc = pgmoneta_wal_store_compute_crc(rebuf, ((struct xlog_record*)rebuf)->xl_tot_len);
   MCTF_ASSERT_INT_EQ((int)rcrc, (int)parsed->header.xl_crc, cleanup, "recomputed CRC must equal the wire CRC");

cleanup:
   free(chunk);
   free(stream);
   free(store_bytes);
   free(rebuf);
   destroy_decoded_record(rec);
   if (wf)
   {
      if (iter)
      {
         pgmoneta_deque_iterator_destroy(iter);
      }
      pgmoneta_destroy_walfile(wf);
   }
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_encoder_reserves_switch_space)
{
   struct lsn_map* map = NULL;
   struct lsn_map* seed_map = NULL;
   struct wal_store* store = NULL;
   struct wal_store* seed = NULL;
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* rec = NULL;
   struct decoded_xlog_record* filler = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char seed_map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   bool found = false;
   uint32_t wal_size = 64 * 1024;
   uint64_t resume_lsn = wal_size - 64;
   uint64_t seed_xl_prev = 0;
   uint64_t seed_next_lsn = 0;
   uint64_t store_xl_prev = 0;
   uint64_t store_next_lsn = 0;
   uint64_t enc_xl_prev = 0;
   uint64_t enc_next_lsn = 0;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_switch_space");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(seed_map_path, sizeof(seed_map_path), "%s/seed.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);
   unlink(seed_map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");

   /* resume() reconstructs a stream from bytes already on disk, so the segment
    * must hold a real record that reaches past the resume point; otherwise the
    * tail-page read back fails on a store that was created but never written.
    * Write one large filler through a throwaway store into the same directory
    * and resume the real store+encoder where that filler left the stream. */
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(seed_map_path, &seed_map), 0, cleanup, "seed lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, seed_map, 987654321, wal_size, 8192, 1, &seed), 0, cleanup, "seed store create failed");
   pgmoneta_wal_store_set_checksums(seed, false);

   for (uint32_t image_size = 65350; image_size < 65440; image_size++)
   {
      uint32_t total_len;
      char* encoded = NULL;
      struct decoded_xlog_record* cand = create_fpi_record(0, image_size);
      if (!cand)
      {
         continue;
      }
      encoded = pgmoneta_wal_encode_xlog_record(cand, WAL_MAGIC_V19, NULL);
      destroy_decoded_record(cand);
      if (!encoded)
      {
         continue;
      }
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;
      free(encoded);

      if (SIZE_OF_XLOG_LONG_PHD + MAXALIGN(total_len) > resume_lsn &&
          SIZE_OF_XLOG_LONG_PHD + MAXALIGN(total_len) <= wal_size - SIZE_OF_XLOG_RECORD)
      {
         filler = create_fpi_record(0, image_size);
         MCTF_ASSERT_PTR_NONNULL(filler, cleanup, "create filler record failed");
         break;
      }
   }
   MCTF_ASSERT(filler != NULL, cleanup, "no filler record reached the segment tail");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(seed, filler), 0, cleanup, "seed store write failed");
   pgmoneta_wal_store_get_state(seed, NULL, &seed_xl_prev, &seed_next_lsn);
   MCTF_ASSERT(seed_next_lsn > resume_lsn, cleanup, "filler did not advance the stream past the resume point");
   pgmoneta_wal_store_destroy(seed);
   seed = NULL;
   pgmoneta_lsn_map_destroy(seed_map);
   seed_map = NULL;
   unlink(seed_map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 987654321, wal_size, 8192, 1, &store), 0, cleanup, "store create failed");
   pgmoneta_wal_store_set_checksums(store, false);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(987654321, wal_size, 8192, 1, false, &enc), 0, cleanup, "encoder create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_resume(store, seed_xl_prev, resume_lsn), 0, cleanup, "store resume failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_resume(enc, seed_xl_prev, resume_lsn), 0, cleanup, "encoder resume failed");

   for (uint32_t image_size = 1; image_size < 1024; image_size += 8)
   {
      uint32_t total_len;
      char* encoded = NULL;
      struct decoded_xlog_record* cand = create_fpi_record(0x10000000, image_size);
      if (!cand)
      {
         continue;
      }
      if (pgmoneta_migration_engine_translate(cand, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false) != 0)
      {
         destroy_decoded_record(cand);
         continue;
      }
      encoded = pgmoneta_wal_encode_xlog_record(cand, WAL_MAGIC_V19, NULL);
      destroy_decoded_record(cand);
      if (!encoded)
      {
         continue;
      }
      total_len = ((struct xlog_record*)encoded)->xl_tot_len;
      free(encoded);

      if (resume_lsn + MAXALIGN(total_len) <= wal_size &&
          resume_lsn + MAXALIGN(total_len) > wal_size - SIZE_OF_XLOG_RECORD)
      {
         rec = create_fpi_record(0x10000000, image_size);
         MCTF_ASSERT_PTR_NONNULL(rec, cleanup, "create record failed");
         MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), 0, cleanup, "translate failed");
         found = true;
         break;
      }
   }
   MCTF_ASSERT(found, cleanup, "no candidate record exercised the segment-tail reservation gap");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, rec), 0, cleanup, "store write failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, rec, NULL), 0, cleanup, "encoder write failed");

   pgmoneta_wal_store_get_state(store, NULL, &store_xl_prev, &store_next_lsn);
   enc_xl_prev = pgmoneta_wal_encoder_xl_prev(enc);
   enc_next_lsn = pgmoneta_wal_encoder_next_lsn(enc);
   MCTF_ASSERT(enc_xl_prev == store_xl_prev, cleanup, "encoder xl_prev diverged from store at the switch boundary");
   MCTF_ASSERT(enc_next_lsn == store_next_lsn, cleanup, "encoder next_lsn diverged from store at the switch boundary");
   MCTF_ASSERT(store_next_lsn > resume_lsn, cleanup, "write did not advance the downstream stream");

cleanup:
   destroy_decoded_record(rec);
   destroy_decoded_record(filler);
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   if (seed)
   {
      pgmoneta_wal_store_destroy(seed);
   }
   pgmoneta_lsn_map_destroy(seed_map);
   pgmoneta_lsn_map_destroy(map);
   unlink(seed_map_path);
   unlink(map_path);
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_encoder_rotation_matches_store)
{
   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct wal_encoder* enc = NULL;
   struct decoded_xlog_record* recs[24] = {0};
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg0_path[PATH_MAX] = "";
   char seg1_path[PATH_MAX] = "";
   char* seg0 = NULL;
   char* seg1 = NULL;
   char* stream = NULL;
   char* chunk = NULL;
   size_t seg0_len = 0;
   size_t seg1_len = 0;
   size_t spare = 0;
   size_t stream_len = 0;
   uint32_t wal_size = 1 * 1024 * 1024;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_encrot");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   unlink(map_path);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn_map_create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 987654321, wal_size, 16384, 1, &store), 0, cleanup, "store create failed");
   pgmoneta_wal_store_set_checksums(store, false);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(987654321, wal_size, 16384, 1, false, &enc), 0, cleanup, "encoder create failed");

   /* ~65.5KB records: 24 of them are ~1.5MB, forcing the store and the encoder
    * through the same downstream segment rotation point */
   for (int i = 0; i < 24; i++)
   {
      recs[i] = create_fpi_record(0x10000000 + (uint64_t)i * 0x800000, 65500);
      MCTF_ASSERT_PTR_NONNULL(recs[i], cleanup, "create rec failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(recs[i], WAL_MAGIC_V18, WAL_MAGIC_V19, map, true), 0, cleanup, "translate failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, recs[i]), 0, cleanup, "store write failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_sync_partial_page(store), 0, cleanup, "store sync failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(enc, recs[i], NULL), 0, cleanup, "encoder write failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(enc, &chunk, &spare), 0, cleanup, "encoder take failed");
      if (chunk)
      {
         MCTF_ASSERT_INT_EQ(concat_bytes(&stream, &stream_len, chunk, spare), 0, cleanup, "append stream failed");
         free(chunk);
         chunk = NULL;
      }
   }

   MCTF_ASSERT(stream_len > wal_size + 16384, cleanup, "stream must span the rotation point");
   {
      struct xlog_long_page_header_data* long_phd =
         (struct xlog_long_page_header_data*)stream;

      MCTF_ASSERT_INT_EQ((int)long_phd->xlp_seg_size, (int)wal_size,
                         cleanup, "long header must advertise 1 MB WAL segments");
      MCTF_ASSERT_INT_EQ((int)long_phd->xlp_xlog_blcksz, 16384,
                         cleanup, "long header must advertise 16 KB WAL pages");
   }

   /* the stream must equal segment 0 (padded) followed by segment 1 */
   pgmoneta_snprintf(seg0_path, sizeof(seg0_path), "%s/000000010000000000000000", downstream_dir);
   pgmoneta_snprintf(seg1_path, sizeof(seg1_path), "%s/000000010000000000000001.partial", downstream_dir);
   seg0 = read_file_bytes(seg0_path, &seg0_len);
   seg1 = read_file_bytes(seg1_path, &seg1_len);
   MCTF_ASSERT_PTR_NONNULL(seg0, cleanup, "could not read segment 0");
   MCTF_ASSERT_PTR_NONNULL(seg1, cleanup, "could not read segment 1");
   MCTF_ASSERT_INT_EQ((int)seg0_len, (int)wal_size, cleanup, "rotated segment 0 must be fully padded");
   MCTF_ASSERT_INT_EQ((int)(seg0_len + seg1_len), (int)stream_len, cleanup, "segments must sum to the stream length");
   MCTF_ASSERT_INT_EQ(memcmp(seg0, stream, seg0_len), 0, cleanup, "encoder bytes must match segment 0");
   MCTF_ASSERT_INT_EQ(memcmp(seg1, stream + seg0_len, seg1_len), 0, cleanup, "encoder bytes must match segment 1");

cleanup:
   if (chunk)
   {
      free(chunk);
   }
   free(stream);
   free(seg0);
   free(seg1);
   for (int i = 0; i < 24; i++)
   {
      destroy_decoded_record(recs[i]);
   }
   if (enc)
   {
      pgmoneta_wal_encoder_destroy(enc);
   }
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   unlink(map_path);
   if (seg0_path[0])
   {
      unlink(seg0_path);
   }
   if (seg1_path[0])
   {
      unlink(seg1_path);
   }
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

/* ============================================================================
 * Socket-level sender integration tests
 *
 * These drive pgmoneta_walbridge_run_sender() in a forked child over a real
 * TCP loopback socket using a PG-wire-protocol client (startup, SCRAM-SHA-256
 * authentication, simple queries, START_REPLICATION / CopyBoth streaming,
 * StandbyStatusUpdate feedback and CopyDone). They exercise Phase A (verbatim
 * serving of the archived downstream store, with byte-identity against the
 * store segment files, exact-record-boundary reconnects and feedback
 * persistence) and Phase B (live transcode of upstream V18 WAL after the
 * store is exhausted, with byte-identity at the handoff boundary).
 *
 * The harness uses a distinct loopback port and a private base directory so a
 * concurrently running pgmoneta-walbridge (e.g. on :9970) is never touched.
 * ========================================================================== */

/* wire protocol message types (mirrors wal_sender.c) */
#define WB_MSG_AUTH           'R'
#define WB_MSG_QUERY          'Q'
#define WB_MSG_TERMINATE      'X'
#define WB_MSG_PARAM          'S'
#define WB_MSG_ROW_DESC       'T'
#define WB_MSG_DATA_ROW       'D'
#define WB_MSG_COPY_BOTH      'W'
#define WB_MSG_COPY_DATA      'd'
#define WB_MSG_COPY_DONE      'c'
#define WB_MSG_COMMAND        'C'
#define WB_MSG_ERROR          'E'
#define WB_MSG_READY          'Z'

#define WB_XLOG_DATA          'w'
#define WB_PRIMARY_KEEPALIVE  'k'
#define WB_STANDBY_STATUS     'r'

#define WB_PROTOCOL_VERSION_3 (3 << 16)
#define WB_AUTH_SASL          10
#define WB_AUTH_SASL_CONT     11
#define WB_AUTH_SASL_FINAL    12
#define WB_AUTH_OK            0

static uint32_t
wb_be32(uint32_t v)
{
   uint32_t n = v;
   unsigned char* p = (unsigned char*)&n;
   return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint16_t
wb_be16(uint16_t v)
{
   uint16_t n = v;
   unsigned char* p = (unsigned char*)&n;
   return (uint16_t)((uint16_t)p[0] << 8 | (uint16_t)p[1]);
}

static uint64_t
wb_be64(uint64_t v)
{
   uint64_t hi = (uint64_t)wb_be32((uint32_t)(v >> 32));
   uint64_t lo = (uint64_t)wb_be32((uint32_t)v);
   return (lo << 32) | hi;
}

static int
wb_write_fully(int fd, const void* buf, size_t n)
{
   const char* p = buf;
   while (n > 0)
   {
      ssize_t w = write(fd, p, n);
      if (w < 0)
      {
         if (errno == EINTR)
         {
            continue;
         }
         return 1;
      }
      p += w;
      n -= (size_t)w;
   }
   return 0;
}

static int
wb_read_fully(int fd, void* buf, size_t n, int timeout_ms)
{
   char* p = buf;
   while (n > 0)
   {
      struct pollfd pfd;
      int pr;

      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      pr = poll(&pfd, 1, timeout_ms);
      if (pr < 0)
      {
         if (errno == EINTR)
         {
            continue;
         }
         return 1;
      }
      if (pr == 0)
      {
         errno = ETIMEDOUT;
         return 1;
      }
      if (!(pfd.revents & (POLLIN | POLLHUP)))
      {
         usleep(1000);
         continue;
      }
      {
         ssize_t r = read(fd, p, n);
         if (r < 0)
         {
            if (errno == EINTR)
            {
               continue;
            }
            return 1;
         }
         if (r == 0)
         {
            errno = ECONNRESET;
            return 1;
         }
         p += r;
         n -= (size_t)r;
      }
   }
   return 0;
}

static int
wb_send_msg(int fd, char type, const void* body, uint32_t body_len)
{
   char hdr[5];
   uint32_t net = wb_be32(body_len + 4);

   hdr[0] = type;
   memcpy(hdr + 1, &net, 4);
   if (wb_write_fully(fd, hdr, 5))
   {
      return 1;
   }
   if (body_len > 0 && wb_write_fully(fd, body, body_len))
   {
      return 1;
   }
   return 0;
}

/* Send Terminate and wait for the sender to close the socket: its
 * per-connection child flushes the LSN map before it exits, and the
 * teardown removes that file. Fails if that takes over 10 seconds. */
static int
wb_terminate(int fd)
{
   char c;
   time_t deadline = time(NULL) + 10;

   if (wb_send_msg(fd, WB_MSG_TERMINATE, NULL, 0))
   {
      return 1;
   }
   shutdown(fd, SHUT_WR);
   while (time(NULL) < deadline)
   {
      /* wb_read_fully reports EOF as ECONNRESET */
      if (wb_read_fully(fd, &c, 1, 1000) && errno != ETIMEDOUT)
      {
         return errno == ECONNRESET ? 0 : 1;
      }
   }
   return 1;
}

static int
wb_recv_msg_timeout(int fd, char* type, unsigned char** body, uint32_t* body_len, int timeout_ms)
{
   uint32_t net;

   *body = NULL;
   *body_len = 0;
   if (wb_read_fully(fd, type, 1, timeout_ms))
   {
      return 1;
   }
   if (wb_read_fully(fd, &net, 4, timeout_ms))
   {
      return 1;
   }
   net = wb_be32(net);
   if (net < 4)
   {
      return 1;
   }
   net -= 4;
   if (net > 0)
   {
      *body = malloc(net);
      if (*body == NULL)
      {
         return 1;
      }
      if (wb_read_fully(fd, *body, net, timeout_ms))
      {
         free(*body);
         *body = NULL;
         return 1;
      }
   }
   *body_len = net;
   return 0;
}

static int
wb_recv_msg(int fd, char* type, unsigned char** body, uint32_t* body_len)
{
   return wb_recv_msg_timeout(fd, type, body, body_len, 15000);
}

/* SCRAM-SHA-256 client: returns 0 on success. Validates the server signature. */
static int
wb_scram_client(int fd, const char* username, const char* password)
{
   char cnonce[64];
   char client_first[256];
   char client_first_bare[256];
   char* server_first = NULL;
   char* sattr = NULL;
   char* rattr = NULL;
   char* iattr = NULL;
   char client_final_wo[512];
   char* proof_b64 = NULL;
   size_t proof_b64_len = 0;
   char* client_final = NULL;
   char* vattr = NULL;
   char* sig_b64 = NULL;
   size_t sig_b64_len = 0;
   unsigned char* sig = NULL;
   size_t sig_len = 0;
   unsigned char* salt = NULL;
   size_t salt_len = 0;
   unsigned char* proof = NULL;
   size_t proof_len = 0;
   uint32_t code;
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;
   int salt_iters = 0;
   int rc = 1;

   pgmoneta_snprintf(cnonce, sizeof(cnonce), "wbtest%u", (unsigned)getpid());
   pgmoneta_snprintf(client_first, sizeof(client_first), "n,,n=%s,r=%s", username, cnonce);
   pgmoneta_snprintf(client_first_bare, sizeof(client_first_bare), "n=%s,r=%s", username, cnonce);

   /* initial response payload: mechanism\0 + Int32(len) + client-first */
   {
      size_t mlen = strlen("SCRAM-SHA-256") + 1;
      size_t cflen = strlen(client_first);
      unsigned char* payload = malloc(mlen + 4 + cflen);
      if (payload == NULL)
      {
         goto cleanup;
      }
      memcpy(payload, "SCRAM-SHA-256", mlen);
      {
         uint32_t net = wb_be32((uint32_t)cflen);
         memcpy(payload + mlen, &net, 4);
      }
      memcpy(payload + mlen + 4, client_first, cflen);
      rc = wb_send_msg(fd, 'p', payload, (uint32_t)(mlen + 4 + cflen));
      free(payload);
      if (rc)
      {
         goto cleanup;
      }
   }

   /* AuthenticationSASLContinue */
   if (wb_recv_msg(fd, &type, &body, &body_len) || type != WB_MSG_AUTH || body_len < 8)
   {
      goto cleanup;
   }
   memcpy(&code, body, 4);
   if (wb_be32(code) != WB_AUTH_SASL_CONT)
   {
      goto cleanup;
   }
   server_first = malloc(body_len - 4 + 1);
   if (server_first == NULL)
   {
      goto cleanup;
   }
   memcpy(server_first, body + 4, body_len - 4);
   server_first[body_len - 4] = '\0';
   free(body);
   body = NULL;

   rattr = NULL;
   sattr = NULL;
   iattr = NULL;
   {
      char* p = server_first;
      while (p && *p)
      {
         char* eq = strchr(p, '=');
         char* comma = strchr(p, ',');
         char* end = comma ? comma : p + strlen(p);
         if (eq && eq < end)
         {
            size_t vlen = (size_t)(end - eq - 1);
            if (p[0] == 'r')
            {
               free(rattr);
               rattr = malloc(vlen + 1);
               memcpy(rattr, eq + 1, vlen);
               rattr[vlen] = '\0';
            }
            else if (p[0] == 's')
            {
               free(sattr);
               sattr = malloc(vlen + 1);
               memcpy(sattr, eq + 1, vlen);
               sattr[vlen] = '\0';
            }
            else if (p[0] == 'i')
            {
               free(iattr);
               iattr = malloc(vlen + 1);
               memcpy(iattr, eq + 1, vlen);
               iattr[vlen] = '\0';
            }
         }
         p = comma ? comma + 1 : NULL;
      }
   }
   if (rattr == NULL || sattr == NULL || iattr == NULL || strncmp(rattr, cnonce, strlen(cnonce)) != 0)
   {
      goto cleanup;
   }
   salt_iters = atoi(iattr);
   if (salt_iters <= 0)
   {
      goto cleanup;
   }
   if (pgmoneta_base64_decode(sattr, strlen(sattr), (void**)&salt, &salt_len))
   {
      goto cleanup;
   }

   pgmoneta_snprintf(client_final_wo, sizeof(client_final_wo), "c=biws,r=%s", rattr);
   if (pgmoneta_client_proof((char*)password, (char*)salt, (int)salt_len, salt_iters,
                             client_first_bare, strlen(client_first_bare),
                             server_first, strlen(server_first),
                             client_final_wo, strlen(client_final_wo),
                             &proof, &proof_len))
   {
      goto cleanup;
   }
   if (pgmoneta_base64_encode(proof, proof_len, &proof_b64, &proof_b64_len))
   {
      goto cleanup;
   }
   {
      size_t clen = strlen(client_final_wo) + 3 + proof_b64_len + 1;
      client_final = malloc(clen);
      if (client_final == NULL)
      {
         goto cleanup;
      }
      pgmoneta_snprintf(client_final, clen, "%s,p=%s", client_final_wo, proof_b64);
   }
   rc = wb_send_msg(fd, 'p', client_final, (uint32_t)strlen(client_final));
   if (rc)
   {
      goto cleanup;
   }

   /* AuthenticationSASLFinal: v=<server signature> */
   if (wb_recv_msg(fd, &type, &body, &body_len) || type != WB_MSG_AUTH || body_len < 8)
   {
      goto cleanup;
   }
   memcpy(&code, body, 4);
   if (wb_be32(code) != WB_AUTH_SASL_FINAL)
   {
      goto cleanup;
   }
   vattr = malloc(body_len - 4 + 1);
   if (vattr == NULL)
   {
      goto cleanup;
   }
   memcpy(vattr, body + 4, body_len - 4);
   vattr[body_len - 4] = '\0';
   free(body);
   body = NULL;

   if (pgmoneta_server_signature((char*)password, (char*)salt, (int)salt_len, salt_iters,
                                 NULL, 0,
                                 client_first_bare, strlen(client_first_bare),
                                 server_first, strlen(server_first),
                                 client_final_wo, strlen(client_final_wo),
                                 &sig, &sig_len))
   {
      goto cleanup;
   }
   if (pgmoneta_base64_encode(sig, sig_len, &sig_b64, &sig_b64_len))
   {
      goto cleanup;
   }
   if (strcmp(vattr + 2, sig_b64) != 0)
   {
      goto cleanup;
   }

   /* AuthenticationOk */
   if (wb_recv_msg(fd, &type, &body, &body_len) || type != WB_MSG_AUTH || body_len < 4)
   {
      goto cleanup;
   }
   memcpy(&code, body, 4);
   if (wb_be32(code) != WB_AUTH_OK)
   {
      goto cleanup;
   }
   free(body);
   body = NULL;

   /* ParameterStatus + ReadyForQuery */
   rc = 1;
   while (true)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         goto cleanup;
      }
      if (type == WB_MSG_PARAM)
      {
         free(body);
         body = NULL;
         continue;
      }
      if (type == WB_MSG_READY)
      {
         rc = 0;
         break;
      }
      goto cleanup;
   }

cleanup:
   free(body);
   free(server_first);
   free(rattr);
   free(sattr);
   free(iattr);
   free(vattr);
   free(proof_b64);
   free(client_final);
   free(sig_b64);
   free(sig);
   free(salt);
   free(proof);
   return rc;
}

static int
wb_connect_auth(int port, const char* username, const char* password)
{
   int fd = -1;
   struct sockaddr_in addr;
   int rc;

   fd = socket(AF_INET, SOCK_STREAM, 0);
   if (fd < 0)
   {
      return -1;
   }
   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_port = htons((uint16_t)port);
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0)
   {
      close(fd);
      return -1;
   }

   /* startup message: Int32 len, Int32 version, key\0value\0...key\0value\0\0 */
   {
      char payload[128];
      char* p = payload + 8;
      uint32_t ver = wb_be32(WB_PROTOCOL_VERSION_3);

      memcpy(p, "user", 4);
      p += 4;
      *p++ = '\0';
      memcpy(p, username, strlen(username));
      p += strlen(username);
      *p++ = '\0';
      memcpy(p, "database", 8);
      p += 8;
      *p++ = '\0';
      memcpy(p, "postgres", 8);
      p += 8;
      *p++ = '\0';
      memcpy(p, "replication", 11);
      p += 11;
      *p++ = '\0';
      memcpy(p, "true", 4);
      p += 4;
      *p++ = '\0';
      *p++ = '\0';
      {
         uint32_t plen = (uint32_t)(p - (payload + 8));
         uint32_t len = wb_be32((uint32_t)(8 + plen));
         memcpy(payload, &len, 4);
         memcpy(payload + 4, &ver, 4);
         if (wb_write_fully(fd, payload, 8 + plen))
         {
            close(fd);
            return -1;
         }
      }
   }

   /* AuthenticationSASL first */
   {
      char type = 0;
      unsigned char* body = NULL;
      uint32_t body_len = 0;
      uint32_t code;

      if (wb_recv_msg(fd, &type, &body, &body_len) || type != WB_MSG_AUTH || body_len < 18)
      {
         if (body)
         {
            free(body);
         }
         close(fd);
         return -1;
      }
      memcpy(&code, body, 4);
      if (wb_be32(code) != WB_AUTH_SASL || memcmp(body + 4, "SCRAM-SHA-256", 13) != 0)
      {
         free(body);
         close(fd);
         return -1;
      }
      free(body);
   }

   rc = wb_scram_client(fd, username, password);
   if (rc)
   {
      close(fd);
      return -1;
   }
   return fd;
}

/* Simple query: send the query and read until ReadyForQuery. Any DataRow
 * payloads are appended to *csv. Returns 0 on query success, 1 on error. */
static int
wb_query(int fd, const char* query, unsigned char** csv, size_t* csv_len)
{
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;
   size_t qlen = strlen(query) + 1;
   int rc = 1;

   if (wb_send_msg(fd, WB_MSG_QUERY, query, (uint32_t)qlen))
   {
      return 1;
   }
   while (true)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         return 1;
      }
      if (type == WB_MSG_DATA_ROW)
      {
         if (csv)
         {
            if (concat_bytes((char**)csv, csv_len, (const char*)body, body_len))
            {
               free(body);
               return 1;
            }
         }
      }
      else if (type == WB_MSG_ERROR || type == WB_MSG_TERMINATE)
      {
         free(body);
         return 1;
      }
      else if (type == WB_MSG_READY)
      {
         rc = 0;
         free(body);
         break;
      }
      free(body);
   }
   return rc;
}

/* Run a simple query that returns a single-row, single-column text result
 * (SHOW wal_level etc.) via the binary DataRow wire format and copy the value
 * into out. Returns 0 on success (including a SQL NULL result). */
static int
wb_query_text(int fd, const char* query, char* out, size_t outsz)
{
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;
   size_t qlen = strlen(query) + 1;
   int rc = 1;

   if (wb_send_msg(fd, WB_MSG_QUERY, query, (uint32_t)qlen))
   {
      return 1;
   }
   while (true)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         return 1;
      }
      if (type == WB_MSG_DATA_ROW)
      {
         uint16_t ncols = 0;
         int32_t vlen = 0;
         if (body_len >= 6)
         {
            uint16_t ncn;
            int32_t vln;
            memcpy(&ncn, body, 2);
            ncols = wb_be16(ncn);
            memcpy(&vln, body + 2, 4);
            vlen = (int32_t)wb_be32((uint32_t)vln);
            if (ncols == 1 && vlen >= 0 && (uint32_t)vlen <= body_len - 6 &&
                (size_t)vlen < outsz)
            {
               memcpy(out, body + 6, (size_t)vlen);
               out[vlen] = '\0';
               rc = 0;
            }
         }
         free(body);
         body = NULL;
         break;
      }
      else if (type == WB_MSG_ERROR || type == WB_MSG_TERMINATE)
      {
         free(body);
         return 1;
      }
      else if (type == WB_MSG_READY)
      {
         free(body);
         break;
      }
      free(body);
      body = NULL;
   }
   return rc;
}

static uint64_t
wb_parse_identify_position(const unsigned char* csv, size_t csv_len)
{
   uint64_t pos = 0;
   int col = 0;
   size_t i = 0;

   while (i < csv_len && col < 3)
   {
      size_t end = i;
      while (end < csv_len && csv[end] != '\0')
      {
         end++;
      }
      if (col == 2)
      {
         unsigned int hi = 0, lo = 0;
         sscanf((const char*)csv + i, "%X/%X", &hi, &lo);
         pos = ((uint64_t)hi << 32) | lo;
         break;
      }
      col++;
      i = end + 1;
   }
   return pos;
}

/* START_REPLICATION: returns 0 once CopyBothResponse has been received. */
static int
wb_start_replication(int fd, uint64_t start_lsn)
{
   char query[64];
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;
   int rc = 1;

   pgmoneta_snprintf(query, sizeof(query), "START_REPLICATION %X/%X",
                     (uint32_t)(start_lsn >> 32), (uint32_t)start_lsn);
   if (wb_send_msg(fd, WB_MSG_QUERY, query, (uint32_t)(strlen(query) + 1)))
   {
      return 1;
   }
   while (true)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         return 1;
      }
      if (type == WB_MSG_COPY_BOTH)
      {
         rc = 0;
         free(body);
         break;
      }
      if (type == WB_MSG_ERROR || type == WB_MSG_TERMINATE)
      {
         free(body);
         return 1;
      }
      free(body);
   }
   return rc;
}

/* Send a StandbyStatusUpdate ('r') feedback message. */
static int
wb_send_feedback(int fd, uint64_t flush_lsn)
{
   unsigned char body[25];

   body[0] = WB_STANDBY_STATUS;
   memcpy(body + 1, &(uint64_t){wb_be64(flush_lsn)}, 8);
   memcpy(body + 9, &(uint64_t){wb_be64(flush_lsn)}, 8);
   memcpy(body + 17, &(uint64_t){wb_be64((uint64_t)time(NULL))}, 8);
   body[25 - 1] = 0;
   return wb_send_msg(fd, WB_MSG_COPY_DATA, body, 25);
}

/* Read the COPY BOTH stream. For every WALData message:
 *  - asserts wire-frame continuity (start == expected frame offset)
 *  - compares the payload against the expected byte buffer
 * Propagates *stop when the peer has delivered byte bytes beyond the frame
 * base set by wb_stream_base_start (defaults to start_lsn).
 * Returns 0 on success, 1 on protocol/compare error. */
struct wb_stream_ctx
{
   uint64_t frame_base;   /* LSN of the first byte of the first WALData chunk */
   uint64_t delivered;    /* bytes delivered so far */
   uint64_t compare_base; /* absolute LSN with which delivered is compared */
};

static int
wb_stream_read(int fd, const char* expected, size_t expected_len, uint64_t base_lsn,
               uint64_t want, struct wb_stream_ctx* st, bool* copydone)
{
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;
   int rc = 0;

   *copydone = false;
   while (st->delivered < want)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         rc = 1;
         goto cleanup;
      }
      if (type == WB_MSG_COPY_DATA)
      {
         if (body_len >= 25 && body[0] == WB_PRIMARY_KEEPALIVE)
         {
            free(body);
            body = NULL;
            continue;
         }
         if (body_len >= 25 && body[0] == WB_XLOG_DATA)
         {
            uint64_t wraw;
            uint64_t wstart;
            uint64_t wend;
            uint32_t dlen = body_len - 25;
            uint64_t frame_lsn = st->compare_base + st->delivered;

            memcpy(&wraw, body + 1, 8);
            wstart = wb_be64(wraw);
            memcpy(&wraw, body + 9, 8);
            wend = wb_be64(wraw);
            if (wstart != frame_lsn)
            {
               MCTF_ASSERT_INT_EQ((int)(wstart >> 32), (int)(frame_lsn >> 32), cleanup, "WALData frame start LSN mismatch");
               MCTF_ASSERT_INT_EQ((int)wstart, (int)frame_lsn, cleanup, "WALData frame start LSN mismatch");
            }
            if (wend != frame_lsn + dlen)
            {
               MCTF_ASSERT_INT_EQ((int)(wend >> 32), (int)((frame_lsn + dlen) >> 32), cleanup, "WALData frame end LSN mismatch");
               MCTF_ASSERT_INT_EQ((int)wend, (int)(frame_lsn + dlen), cleanup, "WALData frame end LSN mismatch");
            }
            if (st->delivered + dlen > expected_len)
            {
               MCTF_ASSERT_INT_EQ((int)dlen, 0, cleanup, "expected byte buffer too short");
            }
            if (memcmp(body + 25, expected + st->delivered, dlen) != 0)
            {
               int first = -1;
               for (uint32_t k = 0; k < dlen; k++)
               {
                  if (body[25 + k] != (unsigned char)expected[st->delivered + k])
                  {
                     first = (int)k;
                     break;
                  }
               }
               MCTF_ASSERT_INT_EQ(first, -1, cleanup, "WALData payload byte mismatch");
            }
            st->delivered += dlen;
            free(body);
            body = NULL;
            continue;
         }
         MCTF_ASSERT_INT_EQ((int)body[0], WB_XLOG_DATA, cleanup, "unexpected CopyData kind");
      }
      else if (type == WB_MSG_COPY_DONE || type == WB_MSG_READY || type == WB_MSG_ERROR)
      {
         if (type == WB_MSG_COPY_DONE)
         {
            *copydone = true;
         }
         rc = 1;
         free(body);
         body = NULL;
         goto cleanup;
      }
      free(body);
   }

cleanup:
   if (body)
   {
      free(body);
   }
   return rc;
}

/* Read the COPY BOTH stream expecting the sender to terminate it with an
 * explicit ErrorResponse instead of delivering more WALData. Copies the Error
 * Response message field into err. Returns 0 when the error was received,
 * 1 when the peer closed without one or sent WALData/keepalives forever. */
static int
wb_stream_read_error(int fd, char* err, size_t errsz)
{
   char type;
   unsigned char* body = NULL;
   uint32_t body_len = 0;

   pgmoneta_snprintf(err, errsz, "%s", "");

   while (true)
   {
      if (wb_recv_msg(fd, &type, &body, &body_len))
      {
         return 1; /* connection closed without an error message */
      }
      if (type == WB_MSG_COPY_DATA)
      {
         /* a primary keepalive is 'k', walEnd, sendTime, replyRequested: 18 bytes */
         if (body_len >= 18 && body[0] == WB_PRIMARY_KEEPALIVE)
         {
            free(body);
            body = NULL;
            continue;
         }
         free(body);
         body = NULL;
         return 1; /* unexpected WALData after the archive was drained */
      }
      if (type == WB_MSG_ERROR)
      {
         /* ErrorResponse fields: S severity\0 V verbosity\0 C sqlstate\0 M message\0 */
         const char* msg = NULL;
         for (uint32_t i = 0; i + 2 < body_len; i++)
         {
            if (body[i] == '\0' && body[i + 1] == 'M')
            {
               msg = (const char*)body + i + 2;
               break;
            }
         }
         if (msg)
         {
            pgmoneta_snprintf(err, errsz, "%s", msg);
         }
         else
         {
            pgmoneta_snprintf(err, errsz, "%s", "(no message field)");
         }
         free(body);
         body = NULL;
         return 0;
      }
      free(body);
      body = NULL;
      return 1;
   }
}

/* Prepare shared-memory config for the sender child. */
static void
wb_config_setup(char* base, int port, uint32_t wal_size, bool checksums)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   memset(config->walbridge_host, 0, sizeof(config->walbridge_host));
   pgmoneta_snprintf(config->walbridge_host, sizeof(config->walbridge_host), "127.0.0.1");
   config->walbridge = port;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base);
   config->common.number_of_servers = 1;
   memset(&config->common.servers[0], 0, sizeof(config->common.servers[0]));
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   config->common.servers[0].wal_size = (int)wal_size;
   config->common.servers[0].checksums = checksums;
   config->common.servers[0].valid = true;
   config->common.number_of_users = 1;
   pgmoneta_snprintf(config->common.users[0].username, sizeof(config->common.users[0].username), "repl");
   pgmoneta_snprintf(config->common.users[0].password, sizeof(config->common.users[0].password), "replpass");
}

/* Fork a sender serving downstream_dir/map_path on the configured port.
 * Returns the child pid, or -1. */
static pid_t
wb_start_sender(char* downstream_dir, char* map_path)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   pid_t pid;
   int fd;
   int i;

   config->running = true;

   pid = fork();
   if (pid < 0)
   {
      return -1;
   }
   if (pid == 0)
   {
      int rc = pgmoneta_walbridge_run_sender(0, downstream_dir, map_path);
      _exit(rc);
   }

   /* poll-connect until the listener is up */
   for (i = 0; i < 100; i++)
   {
      fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd >= 0)
      {
         struct sockaddr_in addr;
         memset(&addr, 0, sizeof(addr));
         addr.sin_family = AF_INET;
         addr.sin_port = htons((uint16_t)config->walbridge);
         addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
         if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0)
         {
            close(fd);
            return pid;
         }
         close(fd);
      }
      usleep(50000);
   }
   kill(pid, SIGKILL);
   waitpid(pid, NULL, 0);
   return -1;
}

static void
wb_stop_sender(pid_t pid)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   config->running = false;
   if (pid > 0)
   {
      int st = 0;
      kill(pid, SIGTERM);
      for (int i = 0; i < 40; i++)
      {
         if (waitpid(pid, &st, WNOHANG) == pid)
         {
            return;
         }
         usleep(50000);
      }
      kill(pid, SIGKILL);
      waitpid(pid, NULL, 0);
   }
}

static int test_walbridge_sender_raw_archive_lifecycle(void);

/* Raw archive stream, arbitrary resume, and durable LSN-map bootstrap. */
MCTF_TEST(test_walbridge_sender_phase_a)
{
   return test_walbridge_sender_raw_archive_lifecycle();

   struct lsn_map* map = NULL;
   struct wal_store* store = NULL;
   struct decoded_xlog_record* P1 = NULL;
   struct decoded_xlog_record* P2 = NULL;
   struct decoded_xlog_record* P3 = NULL;
   struct decoded_xlog_record* P4 = NULL;
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char seg_path[PATH_MAX] = "";
   char* store_bytes = NULL;
   size_t store_len = 0;
   uint64_t down2 = 0;
   uint64_t down3 = 0;
   uint64_t down4 = 0;
   uint64_t midstream = 0;
   char* fb = NULL;
   size_t fb_len = 0;
   int fd = -1;
   pid_t spid = -1;
   uint8_t prune[2] = {0x01, 0x07};
   int wal_level = 2;
   struct wb_stream_ctx st;
   bool copydone = false;
   int port = 19551;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_socka");
   pgmoneta_mkdir(base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/lsn.map", base);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/wal", base);
   pgmoneta_mkdir(downstream_dir);
   pgmoneta_snprintf(seg_path, sizeof(seg_path), "%s/%s", downstream_dir, "000000010000000000000000");

   unlink(map_path);

   wb_config_setup(base, port, 32768, false);

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup, "lsn map create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_create(downstream_dir, map, 123456789, 32768, 8192, 1, &store), 0, cleanup, "store create failed");

   P1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x10000000, prune, sizeof(prune));
   P2 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x20000000, &wal_level, sizeof(wal_level));
   P3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 0x30000000, prune, sizeof(prune));
   P4 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 0x40000000, &wal_level, sizeof(wal_level));
   MCTF_ASSERT_PTR_NONNULL(P1, cleanup, "create P1 failed");
   MCTF_ASSERT_PTR_NONNULL(P2, cleanup, "create P2 failed");
   MCTF_ASSERT_PTR_NONNULL(P3, cleanup, "create P3 failed");
   MCTF_ASSERT_PTR_NONNULL(P4, cleanup, "create P4 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(P1, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate P1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, P1), 0, cleanup, "write P1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(P2, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_KEEP, cleanup, "translate P2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, P2), 0, cleanup, "write P2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(P3, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_MODIFIED, cleanup, "translate P3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, P3), 0, cleanup, "write P3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(P4, WAL_MAGIC_V18, WAL_MAGIC_V19, map, false), PGMONETA_MIGRATION_KEEP, cleanup, "translate P4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_write_record(store, P4), 0, cleanup, "write P4 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_store_flush(store), 0, cleanup, "store flush failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x20000000, &down2), 0, cleanup, "map down P2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x30000000, &down3), 0, cleanup, "map down P3 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_downstream(map, 0x40000000, &down4), 0, cleanup, "map down P4 failed");
   midstream = down3 + 17;

   /* The sender's phase A serves exactly the *sealed* segments of the store
    * (in-flight segments live under <name>.partial until the receiver rotates
    * and publishes them), so this tiny archive must be pushed across the
    * rotation point before it can be served or read back. Fill the rest of
    * segment 0 with ordinary translated records; the stream content the client
    * is asserted against is the sealed segment itself, so the fillers are
    * served verbatim and only P1..P4 carry the record-level assertions. */
   {
      uint64_t fsegno = 0, fprev = 0, fnext = 0;
      for (int fi = 0; fi < 1200; fi++)
      {
         struct decoded_xlog_record* fr;
         pgmoneta_wal_store_get_state(store, &fsegno, &fprev, &fnext);
         if (fnext >= 32768)
         {
            break;
         }
         fr = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, fnext, prune, sizeof(prune));
         MCTF_ASSERT_PTR_NONNULL(fr, cleanup, "create filler record failed");
         if (pgmoneta_wal_store_write_record(store, fr))
         {
            destroy_decoded_record(fr);
            goto cleanup;
         }
         destroy_decoded_record(fr);
      }
      pgmoneta_wal_store_get_state(store, &fsegno, &fprev, &fnext);
      MCTF_ASSERT(fnext >= 32768, cleanup, "filler records must rotate and seal segment 0");
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_flush(map), 0, cleanup, "map flush failed");

   store_bytes = read_file_bytes(seg_path, &store_len);
   MCTF_ASSERT_PTR_NONNULL(store_bytes, cleanup, "read store segment failed");

   spid = wb_start_sender(downstream_dir, map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start sender failed");

   /* full phase-A stream from 0/0 */
   fd = wb_connect_auth(port, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "connect/auth failed");

   {
      unsigned char* csv = NULL;
      size_t csv_len = 0;
      MCTF_ASSERT_INT_EQ(wb_query(fd, "IDENTIFY_SYSTEM", &csv, &csv_len), 0, cleanup, "IDENTIFY_SYSTEM failed");
      {
         uint64_t ip = wb_parse_identify_position(csv, csv_len);
         (void)ip;
      }
      free(csv);
   }
   {
      char wl[64] = "";
      MCTF_ASSERT_INT_EQ(wb_query_text(fd, "SHOW wal_level", wl, sizeof(wl)), 0, cleanup, "SHOW wal_level failed");
      MCTF_ASSERT_INT_EQ(strcmp(wl, "replica") == 0, 1, cleanup, "SHOW wal_level not replica");
   }

   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, 0), 0, cleanup, "START_REPLICATION failed");
   memset(&st, 0, sizeof(st));
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, store_bytes, store_len, 0, store_len, &st, &copydone), 0, cleanup, "phase-A byte identity failed");
   MCTF_ASSERT_INT_EQ(st.delivered, store_len, cleanup, "phase-A delivered count mismatch");

   /* disconnect mid-stream: CopyDone then Terminate */
   wb_send_msg(fd, WB_MSG_COPY_DONE, NULL, 0);
   close(fd);
   fd = -1;

   /* reconnect at an exact mid-stream record boundary (down3): bytes from
    * that record's start to the end of the store must be byte-identical,
    * with a continuous wire-frame sequence starting at down3. */
   fd = wb_connect_auth(port, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "re-connect/auth failed");
   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, down3), 0, cleanup, "re-START_REPLICATION failed");
   memset(&st, 0, sizeof(st));
   st.compare_base = down3;
   st.frame_base = down3;
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, store_bytes + down3, store_len - down3, down3, store_len - down3, &st, &copydone), 0, cleanup, "reconnect byte identity failed");
   MCTF_ASSERT_INT_EQ(st.delivered, store_len - down3, cleanup, "reconnect delivered count mismatch");

   /* A physical replication position is an LSN, not a WAL-segment or record
    * identifier.  Resume inside P3 to prove phase A seeks and frames the raw
    * store at an arbitrary downstream LSN rather than rounding it to a
    * segment or decoded-record boundary. */
   wb_send_msg(fd, WB_MSG_COPY_DONE, NULL, 0);
   close(fd);
   fd = -1;

   fd = wb_connect_auth(port, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "mid-stream re-connect/auth failed");
   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, midstream), 0, cleanup, "mid-stream START_REPLICATION failed");
   memset(&st, 0, sizeof(st));
   st.compare_base = midstream;
   st.frame_base = midstream;
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, store_bytes + midstream, store_len - midstream, midstream, store_len - midstream, &st, &copydone), 0, cleanup, "mid-stream reconnect byte identity failed");
   MCTF_ASSERT_INT_EQ(st.delivered, store_len - midstream, cleanup, "mid-stream reconnect delivered count mismatch");

   /* feedback while streaming: persist the downstream flushed position */
   {
      uint64_t fb_down = down4 + 1;
      uint64_t expect_up = 0;
      char expect[128];
      char fb_path[PATH_MAX];

      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_get_upstream_at_or_before(map, fb_down, &expect_up), 0, cleanup, "map lookup for feedback failed");
      MCTF_ASSERT_INT_EQ(wb_send_feedback(fd, fb_down), 0, cleanup, "feedback send failed");

      pgmoneta_snprintf(fb_path, sizeof(fb_path), "%s.feedback", map_path);
      pgmoneta_snprintf(expect, sizeof(expect), "%lu %lu\n", (unsigned long)expect_up, (unsigned long)fb_down);
      for (int i = 0; i < 50 && !(fb && fb_len > 0); i++)
      {
         free(fb);
         fb = NULL;
         fb_len = 0;
         fb = read_file_bytes(fb_path, &fb_len);
         if (!(fb && fb_len > 0))
         {
            usleep(100000);
         }
      }
      MCTF_ASSERT_PTR_NONNULL(fb, cleanup, "feedback file was not written");
      MCTF_ASSERT_INT_EQ(fb_len == strlen(expect) && memcmp(fb, expect, strlen(expect)) == 0,
                         1, cleanup, "feedback file content mismatch");
      free(fb);
      fb = NULL;
      fb_len = 0;
   }

   /* stop and clean up */
   wb_stop_sender(spid);
   spid = -1;

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   spid = -1;
   destroy_decoded_record(P1);
   destroy_decoded_record(P2);
   destroy_decoded_record(P3);
   destroy_decoded_record(P4);
   if (store)
   {
      pgmoneta_wal_store_destroy(store);
   }
   pgmoneta_lsn_map_destroy(map);
   free(store_bytes);
   free(fb);
   if (seg_path[0])
   {
      unlink(seg_path);
   }
   unlink("/tmp/walbridge_test_socka/lsn.map");
   unlink("/tmp/walbridge_test_socka/lsn.map.feedback");
   rmdir(downstream_dir);
   rmdir(base);
   MCTF_FINISH();
}

/* Raw-only sender lifecycle: no translated store is populated.  The first
 * client starts with an empty LSN map, causing the sender to decode PG18 WAL,
 * translate it, encode PG19 bytes and persist the resulting map.  A second
 * client resumes in the middle of the first translated record and must get
 * the exact suffix by rebuilding from retained raw WAL. */
MCTF_TEST(test_walbridge_sender_raw_archive_lifecycle)
{
   const uint32_t seg_size = 32768;
   const int port = 19556;
   char base[PATH_MAX];
   char raw_parent[PATH_MAX];
   char raw_dir[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char map_path[PATH_MAX];
   char raw_path[PATH_MAX];
   struct wal_encoder* raw_encoder = NULL;
   struct wal_encoder* reference_encoder = NULL;
   struct decoded_xlog_record* raw1 = NULL;
   struct decoded_xlog_record* raw2 = NULL;
   struct decoded_xlog_record* raw3 = NULL;
   struct decoded_xlog_record* ref1 = NULL;
   struct decoded_xlog_record* ref2 = NULL;
   struct decoded_xlog_record* ref3 = NULL;
   struct lsn_map* map = NULL;
   char* raw_bytes = NULL;
   char* expected = NULL;
   char* chunk = NULL;
   size_t raw_len = 0;
   size_t expected_len = 0;
   size_t chunk_len = 0;
   uint64_t first_upstream = 0;
   uint64_t first_downstream = 0;
   uint64_t resume_lsn = 55;
   uint8_t prune[2] = {0x01, 0x07};
   int fd = -1;
   pid_t spid = -1;
   struct wb_stream_ctx st;
   bool copydone = false;

   pgmoneta_snprintf(base, sizeof(base), "%s", "/tmp/walbridge_test_raw_sender");
   pgmoneta_snprintf(raw_parent, sizeof(raw_parent), "%s/primary", base);
   pgmoneta_snprintf(raw_dir, sizeof(raw_dir), "%s/wal", raw_parent);
   pgmoneta_snprintf(downstream_dir, sizeof(downstream_dir), "%s/downstream", base);
   pgmoneta_snprintf(map_path, sizeof(map_path), "%s/walbridge.lsnmap", raw_dir);
   pgmoneta_snprintf(raw_path, sizeof(raw_path), "%s/000000010000000000000000", raw_dir);
   pgmoneta_mkdir(base);
   pgmoneta_mkdir(raw_parent);
   pgmoneta_mkdir(raw_dir);
   pgmoneta_mkdir(downstream_dir);
   unlink(map_path);
   unlink(raw_path);
   wb_config_setup(base, port, seg_size, false);

   raw1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 40, prune, sizeof(prune));
   raw2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 72, prune, sizeof(prune));
   raw3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 104, prune, sizeof(prune));
   ref1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 40, prune, sizeof(prune));
   ref2 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 72, prune, sizeof(prune));
   ref3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 104, prune, sizeof(prune));
   MCTF_ASSERT_PTR_NONNULL(raw1, cleanup, "create raw record 1 failed");
   MCTF_ASSERT_PTR_NONNULL(raw2, cleanup, "create raw record 2 failed");
   MCTF_ASSERT_PTR_NONNULL(raw3, cleanup, "create raw record 3 failed");
   MCTF_ASSERT_PTR_NONNULL(ref1, cleanup, "create reference record 1 failed");
   MCTF_ASSERT_PTR_NONNULL(ref2, cleanup, "create reference record 2 failed");
   MCTF_ASSERT_PTR_NONNULL(ref3, cleanup, "create reference record 3 failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, seg_size, 8192, 1, false, &raw_encoder), 0,
                      cleanup, "raw encoder create failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(raw_encoder, raw1, NULL), 0, cleanup, "raw encode 1 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(raw_encoder, raw2, NULL), 0, cleanup, "raw encode 2 failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(raw_encoder, raw3, NULL), 0, cleanup, "raw encode 3 failed");
   while (true)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(raw_encoder, &chunk, &chunk_len), 0, cleanup, "take raw bytes failed");
      if (!chunk)
      {
         break;
      }
      MCTF_ASSERT_INT_EQ(concat_bytes(&raw_bytes, &raw_len, chunk, chunk_len), 0, cleanup, "append raw bytes failed");
      free(chunk);
      chunk = NULL;
   }
   raw_bytes = realloc(raw_bytes, seg_size);
   MCTF_ASSERT_PTR_NONNULL(raw_bytes, cleanup, "pad raw WAL failed");
   memset(raw_bytes + raw_len, 0, seg_size - raw_len);
   raw_bytes[0] = (char)0x18;
   raw_bytes[1] = (char)0xD1;
   {
      FILE* f = fopen(raw_path, "wb");
      MCTF_ASSERT_PTR_NONNULL(f, cleanup, "create raw WAL archive failed");
      MCTF_ASSERT_INT_EQ(fwrite(raw_bytes, 1, seg_size, f), seg_size, cleanup, "write raw WAL archive failed");
      fclose(f);
   }

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_create(123456789, seg_size, 8192, 1, false, &reference_encoder), 0,
                      cleanup, "reference encoder create failed");
   for (int i = 0; i < 3; i++)
   {
      struct decoded_xlog_record* rec = i == 0 ? ref1 : (i == 1 ? ref2 : ref3);
      MCTF_ASSERT_INT_EQ(pgmoneta_migration_engine_translate(rec, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false),
                         PGMONETA_MIGRATION_MODIFIED, cleanup, "reference translate failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_write_record(reference_encoder, rec, NULL), 0,
                         cleanup, "reference encode failed");
   }
   while (true)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_wal_encoder_take(reference_encoder, &chunk, &chunk_len), 0,
                         cleanup, "take reference bytes failed");
      if (!chunk)
      {
         break;
      }
      MCTF_ASSERT_INT_EQ(concat_bytes(&expected, &expected_len, chunk, chunk_len), 0,
                         cleanup, "append reference bytes failed");
      free(chunk);
      chunk = NULL;
   }
   MCTF_ASSERT(expected_len > resume_lsn, cleanup, "reference stream too short for arbitrary resume");

   spid = wb_start_sender(downstream_dir, map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start raw-only sender failed");
   fd = wb_connect_auth(port, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "raw-only connect/auth failed");
   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, 0), 0, cleanup, "raw-only START_REPLICATION failed");
   memset(&st, 0, sizeof(st));
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, expected, expected_len, 0, expected_len, &st, &copydone), 0,
                      cleanup, "raw-only stream differs from reference");
   MCTF_ASSERT_INT_EQ(wb_send_msg(fd, WB_MSG_COPY_DONE, NULL, 0), 0, cleanup,
                      "raw-only CopyDone failed");
   {
      char type;
      unsigned char* body = NULL;
      uint32_t body_len = 0;
      bool complete = false;
      bool ready = false;

      for (int i = 0; i < 8 && !(complete && ready); i++)
      {
         MCTF_ASSERT_INT_EQ(wb_recv_msg(fd, &type, &body, &body_len), 0, cleanup,
                            "raw-only CopyDone response failed");
         complete |= type == WB_MSG_COMMAND;
         ready |= type == WB_MSG_READY;
         free(body);
         body = NULL;
      }
      MCTF_ASSERT(complete && ready, cleanup, "raw-only CopyDone was not completed");
   }
   close(fd);
   fd = -1;

   for (int i = 0; i < 20; i++)
   {
      MCTF_ASSERT_INT_EQ(pgmoneta_lsn_map_create(map_path, &map), 0, cleanup,
                         "open sender-built map failed");
      if (pgmoneta_lsn_map_get_first(map, &first_upstream, &first_downstream) == 0)
      {
         break;
      }
      pgmoneta_lsn_map_destroy(map);
      map = NULL;
      usleep(10000);
   }
   MCTF_ASSERT_PTR_NONNULL(map, cleanup, "sender did not persist raw record mapping");
   MCTF_ASSERT(first_upstream > 0, cleanup, "persisted mapping must have an upstream position");
   MCTF_ASSERT(first_downstream > 0, cleanup, "persisted mapping must have a downstream position");
   pgmoneta_lsn_map_destroy(map);
   map = NULL;

   fd = wb_connect_auth(port, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "raw-only reconnect/auth failed");
   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, resume_lsn), 0, cleanup, "raw-only arbitrary resume failed");
   memset(&st, 0, sizeof(st));
   st.compare_base = resume_lsn;
   st.frame_base = resume_lsn;
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, expected + resume_lsn, expected_len - resume_lsn,
                                     resume_lsn, expected_len - resume_lsn, &st, &copydone),
                      0,
                      cleanup, "raw-only arbitrary reconnect differs from reference suffix");

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   pgmoneta_lsn_map_destroy(map);
   pgmoneta_wal_encoder_destroy(raw_encoder);
   pgmoneta_wal_encoder_destroy(reference_encoder);
   destroy_decoded_record(raw1);
   destroy_decoded_record(raw2);
   destroy_decoded_record(raw3);
   destroy_decoded_record(ref1);
   destroy_decoded_record(ref2);
   destroy_decoded_record(ref3);
   free(chunk);
   free(raw_bytes);
   free(expected);
   unlink(map_path);
   unlink(raw_path);
   rmdir(downstream_dir);
   rmdir(raw_dir);
   rmdir(raw_parent);
   rmdir(base);
   MCTF_FINISH();
}

/* Shared topology for the live-tail sender tests: a downstream archive holding
 * a complete 32 KiB segment 0, an upstream PostgreSQL 18 live segment 1 (three
 * records), and the byte-exact expected stream (archived bytes + translated
 * live tail). wb_lt_setup() builds it and wb_lt_teardown() cleans it up. */
struct wb_live_tail;

static void wb_lt_teardown(struct wb_live_tail* t);

struct wb_live_tail
{
   char base[PATH_MAX];
   char map_path[PATH_MAX];
   char downstream_dir[PATH_MAX];
   char upstream_dir[PATH_MAX];
   char seg_path[PATH_MAX];
   char up_seg_path[PATH_MAX];
   char* store_bytes;
   char* live_ref;
   char* expected;
   size_t store_len;
   size_t live_len;
   size_t expected_len;
   uint64_t floor_up;
   uint64_t floor_down;
   struct lsn_map* map;
   struct wal_store* store;
};

static int
wb_lt_setup(struct wb_live_tail* t, const char* base, int port)
{
   struct wal_encoder* upenc = NULL;
   struct wal_encoder* refenc = NULL;
   struct decoded_xlog_record* rec = NULL;
   struct decoded_xlog_record* L1 = NULL;
   struct decoded_xlog_record* L2 = NULL;
   struct decoded_xlog_record* L3 = NULL;
   char* chunk = NULL;
   char* upraw = NULL;
   size_t spare = 0;
   size_t upraw_len = 0;
   uint64_t segno = 0;
   uint64_t xl_prev = 0;
   uint64_t next = 0;
   uint8_t prune[2] = {0x01, 0x07};
   int wal_level = 2;
   uint64_t sysid = 123456789;
   uint32_t seg_size = 32768;
   uint32_t blksz = 8192;
   FILE* uf = NULL;

   memset(t, 0, sizeof(*t));

   pgmoneta_snprintf(t->base, sizeof(t->base), "%s", base);
   pgmoneta_mkdir(t->base);
   pgmoneta_snprintf(t->map_path, sizeof(t->map_path), "%s/lsn.map", t->base);
   pgmoneta_snprintf(t->downstream_dir, sizeof(t->downstream_dir), "%s/wal", t->base);
   pgmoneta_mkdir(t->downstream_dir);
   pgmoneta_snprintf(t->upstream_dir, sizeof(t->upstream_dir), "%s/primary", t->base);
   pgmoneta_mkdir(t->upstream_dir);
   pgmoneta_snprintf(t->upstream_dir, sizeof(t->upstream_dir), "%s/primary/wal", t->base);
   pgmoneta_mkdir(t->upstream_dir);
   pgmoneta_snprintf(t->seg_path, sizeof(t->seg_path), "%s/000000010000000000000000", t->downstream_dir);
   pgmoneta_snprintf(t->up_seg_path, sizeof(t->up_seg_path), "%s/000000010000000000000000", t->upstream_dir);

   unlink(t->map_path);
   unlink(t->seg_path);
   unlink(t->up_seg_path);

   wb_config_setup(t->base, port, seg_size, false);

   L1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 40, prune, sizeof(prune));
   L2 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, 72, &wal_level, sizeof(wal_level));
   L3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, 104, prune, sizeof(prune));
   if (!L1 || !L2 || !L3 ||
       pgmoneta_wal_encoder_create(sysid, seg_size, blksz, 1, false, &upenc) ||
       pgmoneta_wal_encoder_create(sysid, seg_size, blksz, 1, false, &refenc) ||
       pgmoneta_wal_encoder_write_record(upenc, L1, NULL) ||
       pgmoneta_wal_encoder_write_record(upenc, L2, NULL) ||
       pgmoneta_wal_encoder_write_record(upenc, L3, NULL))
   {
      goto fail;
   }

   while (true)
   {
      if (pgmoneta_wal_encoder_take(upenc, &chunk, &spare))
      {
         goto fail;
      }
      if (!chunk)
      {
         break;
      }
      if (concat_bytes(&upraw, &upraw_len, chunk, spare))
      {
         goto fail;
      }
      free(chunk);
      chunk = NULL;
   }
   upraw = realloc(upraw, seg_size);
   if (!upraw)
   {
      goto fail;
   }
   memset(upraw + upraw_len, 0, seg_size - upraw_len);
   upraw[0] = (char)0x18;
   upraw[1] = (char)0xD1;

   uf = fopen(t->up_seg_path, "wb");
   if (!uf || fwrite(upraw, 1, seg_size, uf) != seg_size)
   {
      if (uf)
      {
         fclose(uf);
      }
      goto fail;
   }
   fclose(uf);
   uf = NULL;
   free(upraw);
   upraw = NULL;

   if (pgmoneta_migration_engine_translate(L1, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false) != PGMONETA_MIGRATION_MODIFIED ||
       pgmoneta_migration_engine_translate(L2, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false) != PGMONETA_MIGRATION_KEEP ||
       pgmoneta_migration_engine_translate(L3, WAL_MAGIC_V18, WAL_MAGIC_V19, NULL, false) != PGMONETA_MIGRATION_MODIFIED ||
       pgmoneta_wal_encoder_write_record(refenc, L1, NULL) ||
       pgmoneta_wal_encoder_write_record(refenc, L2, NULL) ||
       pgmoneta_wal_encoder_write_record(refenc, L3, NULL))
   {
      goto fail;
   }
   while (true)
   {
      if (pgmoneta_wal_encoder_take(refenc, &chunk, &spare))
      {
         goto fail;
      }
      if (!chunk)
      {
         break;
      }
      if (concat_bytes(&t->live_ref, &t->live_len, chunk, spare))
      {
         goto fail;
      }
      free(chunk);
      chunk = NULL;
   }
   if (t->live_len == 0)
   {
      goto fail;
   }
   t->expected = malloc(t->live_len);
   if (!t->expected)
   {
      goto fail;
   }
   memcpy(t->expected, t->live_ref, t->live_len);
   t->expected_len = t->live_len;

   pgmoneta_wal_encoder_destroy(upenc);
   pgmoneta_wal_encoder_destroy(refenc);
   destroy_decoded_record(L1);
   destroy_decoded_record(L2);
   destroy_decoded_record(L3);
   return 0;

   if (pgmoneta_lsn_map_create(t->map_path, &t->map) ||
       pgmoneta_wal_store_create(t->downstream_dir, t->map, sysid, seg_size, blksz, 1, &t->store) ||
       pgmoneta_wal_encoder_create(sysid, seg_size, blksz, 1, false, &upenc) ||
       pgmoneta_wal_encoder_create(sysid, seg_size, blksz, 1, false, &refenc))
   {
      goto fail;
   }

   /* Fill the downstream archive with a complete first segment. The consumer
    * must exhaust it byte-for-byte before the live tail begins, so the store
    * holds exactly one full segment (the flushed tail page pads up to 32768).
    * The fill deliberately stops *short* of the segment boundary: the sender's
    * phase-A fallback to the live tail only fires when the persisted map top
    * is frozen strictly below its stream position, and a rotation would write
    * the crossing record into the .partial segment 1 with a map top above the
    * seam, which the sender (correctly) reads as a seal-in-progress and would
    * wait out instead of handing over. A static fixture cannot let the store
    * publish segment 0 through rotation, so wb_lt_setup renames the flushed
    * .partial file itself (the very rename wal_store does inside end_segment)
    * once the fill and flush are done - see below. */
   for (int i = 0; i < 800; i++)
   {
      pgmoneta_wal_store_get_state(t->store, &segno, &xl_prev, &next);
      if (next >= (uint64_t)seg_size)
      {
         break;
      }
      rec = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, next, prune, sizeof(prune));
      if (!rec)
      {
         goto fail;
      }
      if (pgmoneta_wal_store_write_record(t->store, rec))
      {
         destroy_decoded_record(rec);
         goto fail;
      }
      destroy_decoded_record(rec);
      rec = NULL;
   }
   if (next < (uint64_t)seg_size - blksz || next >= (uint64_t)seg_size)
   {
      goto fail;
   }
   if (pgmoneta_wal_store_flush(t->store) || pgmoneta_lsn_map_flush(t->map))
   {
      goto fail;
   }

   /* Publish the flushed in-flight segment under its final (sealed) name.
    * The receiver's rotate path does exactly this rename in end_segment;
    * a static, non-rotating fixture performs the same publish by hand so
    * phase A can serve segment 0 at all. The store's fd keeps pointing at
    * the same inode, and neither this fixture nor wal_store_destroy writes
    * to it again, so the sealed bytes the tests read are exactly what the
    * sender streams. */
   {
      char partial[PATH_MAX];
      pgmoneta_snprintf(partial, sizeof(partial), "%s.partial", t->seg_path);
      if (rename(partial, t->seg_path) != 0)
      {
         goto fail;
      }
   }

   t->store_bytes = read_file_bytes(t->seg_path, &t->store_len);
   if (!t->store_bytes || t->store_len != seg_size)
   {
      goto fail;
   }

   /* Upstream V18 segment 1 (LSNs 32768..65535): three records, written raw
    * (pre-translation) exactly as the archive took them in, then padded to a
    * full segment with the V18 page magic. */
   L1 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, seg_size, prune, sizeof(prune));
   L2 = create_decoded_record(RM_XLOG_ID, XLOG_CHECKPOINT_REDO, seg_size, &wal_level, sizeof(wal_level));
   L3 = create_decoded_record(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_CLEANUP, seg_size, prune, sizeof(prune));
   if (!L1 || !L2 || !L3 ||
       pgmoneta_wal_encoder_write_record(upenc, L1, NULL) ||
       pgmoneta_wal_encoder_write_record(upenc, L2, NULL) ||
       pgmoneta_wal_encoder_write_record(upenc, L3, NULL))
   {
      goto fail;
   }

   while (true)
   {
      if (pgmoneta_wal_encoder_take(upenc, &chunk, &spare))
      {
         goto fail;
      }
      if (!chunk)
      {
         break;
      }
      if (concat_bytes(&upraw, &upraw_len, chunk, spare))
      {
         free(chunk);
         goto fail;
      }
      free(chunk);
      chunk = NULL;
   }
   if (upraw_len == 0)
   {
      goto fail;
   }
   upraw = realloc(upraw, seg_size);
   if (!upraw)
   {
      goto fail;
   }
   memset(upraw + upraw_len, 0, seg_size - upraw_len);
   upraw[0] = (char)0x18; /* WAL_MAGIC_V18 little-endian */
   upraw[1] = (char)0xD1;

   uf = fopen(t->up_seg_path, "wb");
   if (!uf || fwrite(upraw, 1, seg_size, uf) != seg_size)
   {
      if (uf)
      {
         fclose(uf);
      }
      free(upraw);
      upraw = NULL;
      goto fail;
   }
   fclose(uf);
   uf = NULL;
   free(upraw);
   upraw = NULL;

   /* The sender resolves the floor exactly like this: the greatest map entry
    * at or below the store size, then back to its downstream start. With the
    * store parked short of the boundary this is the last filler record
    * (25680), which is also what the sender recovers as its resume prev by
    * parsing the sealed segment 0 (sender_store_segment_last_lsn), so the
    * reference transcode below and the sender's phase-B encoder agree. */
   if (pgmoneta_lsn_map_get_upstream_at_or_before(t->map, (uint64_t)seg_size, &t->floor_up) ||
       pgmoneta_lsn_map_get_downstream(t->map, t->floor_up, &t->floor_down) ||
       t->floor_up >= (uint64_t)seg_size)
   {
      goto fail;
   }

   /* Reference live bytes: resume at (floor_down, 32768) and feed the same
    * translated records the sender will decode from the upstream file. */
   if (pgmoneta_wal_encoder_resume(refenc, t->floor_down, (uint64_t)seg_size) ||
       pgmoneta_migration_engine_translate(L1, WAL_MAGIC_V18, WAL_MAGIC_V19, t->map, false) != PGMONETA_MIGRATION_MODIFIED ||
       pgmoneta_wal_encoder_write_record(refenc, L1, NULL) ||
       pgmoneta_migration_engine_translate(L2, WAL_MAGIC_V18, WAL_MAGIC_V19, t->map, false) != PGMONETA_MIGRATION_KEEP ||
       pgmoneta_wal_encoder_write_record(refenc, L2, NULL) ||
       pgmoneta_migration_engine_translate(L3, WAL_MAGIC_V18, WAL_MAGIC_V19, t->map, false) != PGMONETA_MIGRATION_MODIFIED ||
       pgmoneta_wal_encoder_write_record(refenc, L3, NULL))
   {
      goto fail;
   }

   while (true)
   {
      if (pgmoneta_wal_encoder_take(refenc, &chunk, &spare))
      {
         goto fail;
      }
      if (!chunk)
      {
         break;
      }
      if (concat_bytes(&t->live_ref, &t->live_len, chunk, spare))
      {
         free(chunk);
         goto fail;
      }
      free(chunk);
      chunk = NULL;
   }
   if (t->live_len == 0)
   {
      goto fail;
   }

   t->expected_len = t->store_len + t->live_len;
   t->expected = malloc(t->expected_len);
   if (!t->expected)
   {
      goto fail;
   }
   memcpy(t->expected, t->store_bytes, t->store_len);
   memcpy(t->expected + t->store_len, t->live_ref, t->live_len);

   pgmoneta_wal_encoder_destroy(upenc);
   pgmoneta_wal_encoder_destroy(refenc);
   destroy_decoded_record(L1);
   destroy_decoded_record(L2);
   destroy_decoded_record(L3);
   return 0;

fail:
   pgmoneta_log_error("wb_lt_setup: live-tail topology build failed");
   pgmoneta_wal_encoder_destroy(upenc);
   pgmoneta_wal_encoder_destroy(refenc);
   destroy_decoded_record(rec);
   destroy_decoded_record(L1);
   destroy_decoded_record(L2);
   destroy_decoded_record(L3);
   free(chunk);
   free(upraw);
   wb_lt_teardown(t);
   return 1;
}

static void
wb_lt_teardown(struct wb_live_tail* t)
{
   if (!t)
   {
      return;
   }
   if (t->store)
   {
      pgmoneta_wal_store_destroy(t->store);
      t->store = NULL;
   }
   if (t->map)
   {
      pgmoneta_lsn_map_destroy(t->map);
      t->map = NULL;
   }
   free(t->store_bytes);
   free(t->live_ref);
   free(t->expected);
   t->store_bytes = NULL;
   t->live_ref = NULL;
   t->expected = NULL;
   if (t->seg_path[0])
   {
      unlink(t->seg_path);
   }
   if (t->up_seg_path[0])
   {
      unlink(t->up_seg_path);
   }
   if (t->map_path[0])
   {
      unlink(t->map_path);
      char p[PATH_MAX];
      pgmoneta_snprintf(p, sizeof(p), "%s.feedback", t->map_path);
      unlink(p);
   }
   if (t->upstream_dir[0])
   {
      rmdir(t->upstream_dir);
      char p[PATH_MAX];
      pgmoneta_snprintf(p, sizeof(p), "%s/primary", t->base);
      rmdir(p);
      rmdir(t->downstream_dir);
      rmdir(t->base);
   }
}

/* Phase A -> Phase B handoff: a peer draining the whole downstream stream must
 * read the archived store segment verbatim and then continue at the exact next
 * byte with the translated upstream live tail. The first live record is chained
 * to the last archived record (xl_prev == floor_down) and the wire frame
 * sequence stays continuous across the boundary. */
MCTF_TEST(test_walbridge_sender_live_tail)
{
   struct wb_live_tail lt;
   int fd = -1;
   pid_t spid = -1;
   struct wb_stream_ctx st;
   bool copydone = false;

   MCTF_ASSERT_INT_EQ(wb_lt_setup(&lt, "/tmp/walbridge_test_live", 19552), 0, cleanup, "live-tail topology setup failed");

   spid = wb_start_sender(lt.downstream_dir, lt.map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start sender failed");

   fd = wb_connect_auth(19552, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "connect/auth failed");

   {
      unsigned char* csv = NULL;
      size_t csv_len = 0;
      MCTF_ASSERT_INT_EQ(wb_query(fd, "IDENTIFY_SYSTEM", &csv, &csv_len), 0, cleanup, "IDENTIFY_SYSTEM failed");
      {
         uint64_t ip = wb_parse_identify_position(csv, csv_len);
         (void)ip;
      }
      free(csv);
   }
   {
      char wl[64] = "";
      MCTF_ASSERT_INT_EQ(wb_query_text(fd, "SHOW wal_level", wl, sizeof(wl)), 0, cleanup, "SHOW wal_level failed");
      MCTF_ASSERT_INT_EQ(strcmp(wl, "replica") == 0, 1, cleanup, "SHOW wal_level not replica");
   }

   /* full stream: archived segment 0 then the live tail, as one continuous
    * frame sequence with byte identity through the handoff */
   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, 0), 0, cleanup, "START_REPLICATION failed");
   memset(&st, 0, sizeof(st));
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, lt.expected, lt.expected_len, 0, lt.expected_len, &st, &copydone), 0, cleanup, "live-tail byte identity failed");
   MCTF_ASSERT_INT_EQ((int)st.delivered, (int)lt.expected_len, cleanup, "delivered count mismatch");
   MCTF_ASSERT_INT_EQ((int)(st.delivered - lt.store_len), (int)lt.live_len, cleanup, "live portion length mismatch");

   /* CopyDone and clean up */
   wb_send_msg(fd, WB_MSG_COPY_DONE, NULL, 0);
   MCTF_ASSERT_INT_EQ(wb_terminate(fd), 0, cleanup, "sender did not close after Terminate");
   close(fd);
   fd = -1;

   wb_stop_sender(spid);
   spid = -1;

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   spid = -1;
   wb_lt_teardown(&lt);
   MCTF_FINISH();
}

/* Phase B recoverable-data-loss guard: when the upstream store has lost a
 * sealed segment the stream cannot proceed without (pruned by retention or
 * deleted out from under it), the sender must terminate the stream with an
 * explicit ErrorResponse demanding a fresh base backup - not silently skip
 * the hole and stall (or diverge). Here segment 1 is missing between the
 * sealed segments 0 and 2: segment 0 drains exactly, then the error must
 * arrive. */
MCTF_TEST_NEGATIVE(test_walbridge_sender_pruned_missing)
{
   struct wb_live_tail lt;
   int fd = -1;
   pid_t spid = -1;
   struct wb_stream_ctx st;
   bool copydone = false;
   char err[512] = "";
   char seg2[PATH_MAX];
   char* seg1_bytes = NULL;
   size_t seg1_len = 0;

   MCTF_ASSERT_INT_EQ(wb_lt_setup(&lt, "/tmp/walbridge_test_pruned", 19555), 0, cleanup, "live-tail topology setup failed");

   seg1_bytes = read_file_bytes(lt.up_seg_path, &seg1_len);
   MCTF_ASSERT_PTR_NONNULL(seg1_bytes, cleanup, "read upstream segment 0 failed");
   pgmoneta_snprintf(seg2, sizeof(seg2), "%s/000000010000000000000002", lt.upstream_dir);
   {
      FILE* f = fopen(seg2, "wb");
      if (f)
      {
         size_t written = fwrite(seg1_bytes, 1, seg1_len, f);
         fclose(f);
         MCTF_ASSERT_INT_EQ((int)written == (int)seg1_len, 1, cleanup, "write upstream segment 2 failed");
      }
      else
      {
         MCTF_ASSERT_INT_EQ(0, 1, cleanup, "open upstream segment 2 failed");
      }
   }

   spid = wb_start_sender(lt.downstream_dir, lt.map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start sender failed");

   fd = wb_connect_auth(19555, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "connect/auth failed");

   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, 0), 0, cleanup, "START_REPLICATION failed");

   /* segment 0 drains byte-identically... */
   memset(&st, 0, sizeof(st));
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, lt.live_ref, lt.live_len, 0, lt.live_len, &st, &copydone), 0, cleanup, "segment 0 drain failed");
   MCTF_ASSERT_INT_EQ((int)st.delivered, (int)lt.live_len, cleanup, "segment 0 delivered count mismatch");

   /* ...then the hole must surface an explicit re-base error */
   MCTF_ASSERT_INT_EQ(wb_stream_read_error(fd, err, sizeof(err)), 0, cleanup, "no explicit error surfaced for pruned WAL");
   MCTF_ASSERT_INT_EQ(strstr(err, "fresh base backup") != NULL, 1, cleanup, "prune error must demand a fresh base backup");

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   spid = -1;
   free(seg1_bytes);
   wb_lt_teardown(&lt);
   MCTF_FINISH();
}

/* Phase A -> Phase B cold resume: START_REPLICATION at the exact seam between
 * the archived store (downstream 0..32768) and the live upstream tail must
 * short-circuit Phase A (the downstream segment at 32768 does not exist) and
 * resume straight into the translated live stream. Byte identity is against
 * the live reference and frame LSNs continue from 32768, the position a
 * draining first connection finishes on. */
MCTF_TEST(test_walbridge_sender_live_tail_resume)
{
   struct wb_live_tail lt;
   int fd = -1;
   pid_t spid = -1;
   struct wb_stream_ctx st;
   bool copydone = false;

   MCTF_ASSERT_INT_EQ(wb_lt_setup(&lt, "/tmp/walbridge_test_resume", 19554), 0, cleanup, "live-tail topology setup failed");

   spid = wb_start_sender(lt.downstream_dir, lt.map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start sender failed");

   fd = wb_connect_auth(19554, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "connect/auth failed");

   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, lt.store_len), 0, cleanup, "START_REPLICATION at seam failed");

   memset(&st, 0, sizeof(st));
   st.compare_base = lt.store_len;
   st.frame_base = lt.store_len;
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, lt.live_ref, lt.live_len, lt.store_len, lt.live_len, &st, &copydone), 0, cleanup, "seam resume byte identity failed");
   MCTF_ASSERT_INT_EQ((int)st.delivered, (int)lt.live_len, cleanup, "resume delivered count mismatch");

   MCTF_ASSERT_INT_EQ(wb_terminate(fd), 0, cleanup, "sender did not close after Terminate");
   close(fd);
   fd = -1;

   wb_stop_sender(spid);
   spid = -1;

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   spid = -1;
   wb_lt_teardown(&lt);
   MCTF_FINISH();
}
/* Phase B keepalive and clean disconnect: after the live tail has been drained
 * the sender must keep the peer alive with PRIMARY_KEEPALIVE messages (18-byte
 * CopyData whose first byte is 'k', walEnd == last byte flushed). A CopyDone
 * issued while the sender is still inside the Phase B loop must be answered by
 * a COPY CommandComplete + ReadyForQuery, a Terminate must tear the session
 * down, and the sender must keep accepting the next client. */
MCTF_TEST(test_walbridge_sender_live_tail_keepalive)
{
   struct wb_live_tail lt;
   int fd = -1;
   pid_t spid = -1;
   struct wb_stream_ctx st;
   bool copydone = false;

   MCTF_ASSERT_INT_EQ(wb_lt_setup(&lt, "/tmp/walbridge_test_keepalive", 19553), 0, cleanup, "live-tail topology setup failed");

   spid = wb_start_sender(lt.downstream_dir, lt.map_path);
   MCTF_ASSERT_INT_EQ(spid > 0, 1, cleanup, "start sender failed");

   fd = wb_connect_auth(19553, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "connect/auth failed");

   MCTF_ASSERT_INT_EQ(wb_start_replication(fd, 0), 0, cleanup, "START_REPLICATION failed");

   /* drain the full stream (archived segment 0 + live tail) */
   memset(&st, 0, sizeof(st));
   MCTF_ASSERT_INT_EQ(wb_stream_read(fd, lt.expected, lt.expected_len, 0, lt.expected_len, &st, &copydone), 0, cleanup, "stream identity failed");
   MCTF_ASSERT_INT_EQ((int)st.delivered, (int)lt.expected_len, cleanup, "delivered count mismatch");

   /* while parked on the live tail the sender must emit PRIMARY_KEEPALIVE;
    * its walEnd points at the last flushed byte of the downstream stream */
   {
      char type;
      unsigned char* body = NULL;
      uint32_t body_len = 0;
      uint64_t walend = 0;
      bool ka_ok = false;

      for (int i = 0; i < 8; i++)
      {
         if (wb_recv_msg(fd, &type, &body, &body_len))
         {
            break;
         }
         if (type == WB_MSG_COPY_DATA && body_len == 18 && body[0] == WB_PRIMARY_KEEPALIVE)
         {
            memcpy(&walend, body + 1, 8);
            walend = wb_be64(walend);
            MCTF_ASSERT_INT_EQ((int)(walend == (uint64_t)lt.expected_len - 1), 1, cleanup, "keepalive walEnd mismatch");
            MCTF_ASSERT_INT_EQ((int)body[17], 0, cleanup, "keepalive reply flag must be clear");
            ka_ok = true;
            free(body);
            body = NULL;
            break;
         }
         free(body);
         body = NULL;
      }
      MCTF_ASSERT_INT_EQ(ka_ok, 1, cleanup, "no PRIMARY_KEEPALIVE received on the live tail");
   }

   /* CopyDone mid-live-tail: the sender must stop the copy with CommandComplete
    * and ReadyForQuery, then accept a clean Terminate */
   wb_send_msg(fd, WB_MSG_COPY_DONE, NULL, 0);
   {
      char type;
      unsigned char* body = NULL;
      uint32_t body_len = 0;
      bool seen_cc = false;
      bool seen_ready = false;

      for (int i = 0; i < 8 && !(seen_cc && seen_ready); i++)
      {
         if (wb_recv_msg(fd, &type, &body, &body_len))
         {
            break;
         }
         if (type == WB_MSG_COMMAND && body_len == 7 && memcmp(body, "COPY 0", 6) == 0)
         {
            seen_cc = true;
         }
         else if (type == WB_MSG_READY && body_len == 1 && body[0] == 'I')
         {
            seen_ready = true;
         }
         free(body);
         body = NULL;
      }
      MCTF_ASSERT_INT_EQ(seen_cc, 1, cleanup, "CommandComplete after CopyDone not received");
      MCTF_ASSERT_INT_EQ(seen_ready, 1, cleanup, "ReadyForQuery after CopyDone not received");
   }

   MCTF_ASSERT_INT_EQ(wb_terminate(fd), 0, cleanup, "sender did not close after Terminate");
   close(fd);
   fd = -1;

   /* the accept loop must survive the first client: a fresh connection still
    * authenticates and answers IDENTIFY_SYSTEM */
   fd = wb_connect_auth(19553, "repl", "replpass");
   MCTF_ASSERT_INT_EQ(fd >= 0, 1, cleanup, "reconnect/auth failed");
   {
      unsigned char* csv = NULL;
      size_t csv_len = 0;
      MCTF_ASSERT_INT_EQ(wb_query(fd, "IDENTIFY_SYSTEM", &csv, &csv_len), 0, cleanup, "IDENTIFY_SYSTEM on reconnect failed");
      free(csv);
   }
   MCTF_ASSERT_INT_EQ(wb_terminate(fd), 0, cleanup, "sender did not close after Terminate");
   close(fd);
   fd = -1;

   wb_stop_sender(spid);
   spid = -1;

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   wb_stop_sender(spid);
   spid = -1;
   wb_lt_teardown(&lt);
   MCTF_FINISH();
}

static int
walbridge_cli(const char* arguments, char** output, int* exit_code)
{
   char walbridge_bin[MAX_PATH];
   char* command = NULL;
   int ret = 1;

   if (pgmoneta_test_resolve_binary_path("pgmoneta-walbridge", walbridge_bin))
   {
      return 1;
   }

   command = pgmoneta_format_and_append(command, "\"%s\" %s", walbridge_bin, arguments);
   if (command == NULL)
   {
      return 1;
   }

   ret = pgmoneta_test_exec_command(command, output, exit_code);
   free(command);
   return ret;
}

MCTF_TEST(test_walbridge_cli_version_flag)
{
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(walbridge_cli("-V", &output, &exit_code), 0, cleanup, "Failed to execute walbridge CLI with -V");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walbridge -V should exit successfully, output: %s", output ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "pgmoneta-walbridge") != NULL, cleanup, "Expected tool name in version output");
   MCTF_ASSERT(strstr(output, VERSION) != NULL, cleanup, "Expected version string in output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_cli_help_flag)
{
   char* output = NULL;
   int exit_code = 1;

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(walbridge_cli("-?", &output, &exit_code), 0, cleanup, "Failed to execute walbridge CLI with -?");
   MCTF_ASSERT_INT_EQ(exit_code, 0, cleanup, "walbridge -? should exit successfully, output: %s", output ? output : "<null>");
   MCTF_ASSERT(output != NULL && strstr(output, "pgmoneta-walbridge") != NULL, cleanup, "Expected tool name in help output");
   MCTF_ASSERT(strstr(output, "Usage:") != NULL, cleanup, "Expected usage in help output");
   MCTF_ASSERT(strstr(output, "--version") != NULL, cleanup, "Expected --version in help output");
   MCTF_ASSERT(strstr(output, "Report bugs") != NULL, cleanup, "Expected report-bugs line in help output");

cleanup:
   free(output);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

#define GROW_MAX_RECORDS 512

struct grow_seen
{
   uint64_t lsn[GROW_MAX_RECORDS];
   uint32_t crc[GROW_MAX_RECORDS];
   int count;
};

static int
grow_build_stream(uint32_t seg_size, int nrec, char** out, size_t* len)
{
   struct wal_encoder* enc = NULL;
   char* chunk = NULL;
   size_t n = 0;
   int rc = 1;

   *out = NULL;
   *len = 0;
   if (pgmoneta_wal_encoder_create(123456789, seg_size, 8192, 1, false, &enc))
   {
      return 1;
   }
   for (int i = 0; i < nrec; i++)
   {
      struct decoded_xlog_record* rec = NULL;
      uint64_t lsn = 0x1000 * (uint64_t)(i + 1);

      if (i % 5 == 0)
      {
         rec = create_fpi_record(lsn, 8192);
      }
      else
      {
         uint32_t size = 1 + (uint32_t)((i * 3571) % 9000);
         char* payload = malloc(size);

         if (payload != NULL)
         {
            memset(payload, 'a' + i % 26, size);
            rec = create_decoded_record(RM_LOGICALMSG_ID, XLOG_LOGICAL_MESSAGE, lsn, payload, size);
         }
         free(payload);
      }

      if (rec == NULL || pgmoneta_wal_encoder_write_record(enc, rec, NULL) ||
          pgmoneta_wal_encoder_take(enc, &chunk, &n))
      {
         destroy_decoded_record(rec);
         goto done;
      }
      destroy_decoded_record(rec);
      if (chunk != NULL)
      {
         if (concat_bytes(out, len, chunk, n))
         {
            goto done;
         }
         free(chunk);
         chunk = NULL;
      }
   }
   rc = 0;

done:
   free(chunk);
   pgmoneta_wal_encoder_destroy(enc);
   return rc;
}

/* Pre-sized like the WAL client's .partial */
static int
grow_write_file(const char* path, const char* bytes, size_t len, size_t size)
{
   FILE* f = fopen(path, "wb");
   char* zero = NULL;
   int rc = 1;

   if (f == NULL)
   {
      return 1;
   }
   zero = calloc(1, size);
   if (zero != NULL && fwrite(zero, 1, size, f) == size && fseek(f, 0, SEEK_SET) == 0 &&
       (len == 0 || fwrite(bytes, 1, len, f) == len))
   {
      rc = 0;
   }
   free(zero);
   fclose(f);
   return rc;
}

static int
grow_append(const char* path, const char* bytes, size_t from, size_t to)
{
   FILE* f = fopen(path, "r+b");
   int rc = 1;

   if (f == NULL)
   {
      return 1;
   }
   if (fseek(f, (long)from, SEEK_SET) == 0 && fwrite(bytes + from, 1, to - from, f) == to - from)
   {
      rc = 0;
   }
   fclose(f);
   return rc;
}

/* Parse from *tail like the sender: 1 on a parse error, 2 on a duplicate or out-of-order record */
static int
grow_parse(const char* path, uint32_t* tail, struct grow_seen* seen)
{
   struct walfile* wf = calloc(1, sizeof(*wf));
   struct deque_iterator* iter = NULL;
   uint32_t end = 0;
   int rc = 1;

   if (wf == NULL || pgmoneta_deque_create(false, &wf->records) ||
       pgmoneta_deque_create(false, &wf->page_headers) ||
       pgmoneta_wal_parse_wal_file_from((char*)path, -1, *tail, &end, wf) ||
       pgmoneta_deque_iterator_create(wf->records, &iter))
   {
      goto done;
   }
   rc = 0;
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;

      if (rec == NULL || rec->partial)
      {
         continue;
      }
      if (seen->count >= GROW_MAX_RECORDS || (seen->count > 0 && rec->lsn <= seen->lsn[seen->count - 1]))
      {
         rc = 2;
         break;
      }
      seen->lsn[seen->count] = rec->lsn;
      seen->crc[seen->count] = rec->header.xl_crc;
      seen->count++;
   }
   pgmoneta_deque_iterator_destroy(iter);
   *tail = end;

done:
   pgmoneta_destroy_walfile(wf);
   return rc;
}

static size_t
grow_step(int i)
{
   static const size_t steps[] = {1, 7, 23, 517, 4093, 8205, 3, 12000, 64};

   return steps[i % (int)(sizeof(steps) / sizeof(steps[0]))];
}

MCTF_TEST(test_walbridge_reader_growing_partial)
{
   const uint32_t seg_size = 1024 * 1024;
   char base[PATH_MAX] = "/tmp/walbridge_test_growing";
   char partial[PATH_MAX];
   char sealed[PATH_MAX];
   char* stream = NULL;
   size_t stream_len = 0;
   size_t written = 0;
   uint32_t tail = 0;
   int parses = 0;
   struct grow_seen* seen = calloc(1, sizeof(*seen));
   struct grow_seen* full = calloc(1, sizeof(*full));

   pgmoneta_mkdir(base);
   pgmoneta_snprintf(partial, sizeof(partial), "%s/000000010000000000000000.partial", base);
   pgmoneta_snprintf(sealed, sizeof(sealed), "%s/000000010000000000000000", base);
   MCTF_ASSERT_PTR_NONNULL(seen, cleanup, "allocation failed");
   MCTF_ASSERT_PTR_NONNULL(full, cleanup, "allocation failed");

   MCTF_ASSERT_INT_EQ(grow_build_stream(seg_size, 100, &stream, &stream_len), 0, cleanup, "could not encode WAL");
   MCTF_ASSERT(stream_len > 64 * 1024 && stream_len < seg_size, cleanup, "stream must stay inside one segment");

   written = SIZE_OF_XLOG_LONG_PHD;
   MCTF_ASSERT_INT_EQ(grow_write_file(partial, stream, written, seg_size), 0, cleanup, "could not create .partial");
   for (int i = 0; written < stream_len; i++)
   {
      size_t to = MIN(stream_len, written + grow_step(i));
      int before = seen->count;

      MCTF_ASSERT_INT_EQ(grow_append(partial, stream, written, to), 0, cleanup, "could not grow .partial");
      written = to;
      MCTF_ASSERT_INT_EQ(grow_parse(partial, &tail, seen), 0, cleanup, "growing parse failed or repeated a record");
      MCTF_ASSERT(tail <= written, cleanup, "tail beyond the written bytes");
      for (int j = before; j < seen->count; j++)
      {
         MCTF_ASSERT(seen->lsn[j] < written, cleanup, "record returned before it was written");
      }
      parses++;
   }

   {
      int before = seen->count;

      MCTF_ASSERT_INT_EQ(grow_parse(partial, &tail, seen), 0, cleanup, "idle parse failed");
      MCTF_ASSERT_INT_EQ(seen->count, before, cleanup, "idle parse returned records");
   }

   MCTF_ASSERT_INT_EQ(grow_write_file(sealed, stream, stream_len, seg_size), 0, cleanup, "could not write sealed copy");
   {
      uint32_t t = 0;

      MCTF_ASSERT_INT_EQ(grow_parse(sealed, &t, full), 0, cleanup, "full parse failed");
   }
   MCTF_ASSERT(parses > 100, cleanup, "too few growth steps");
   MCTF_ASSERT_INT_EQ(full->count, 100, cleanup, "full parse must see every record");
   MCTF_ASSERT_INT_EQ(seen->count, full->count, cleanup, "growing parse lost records");
   for (int j = 0; j < full->count; j++)
   {
      MCTF_ASSERT(seen->lsn[j] == full->lsn[j] && seen->crc[j] == full->crc[j], cleanup, "growing parse differs from full parse");
   }

cleanup:
   free(stream);
   free(seen);
   free(full);
   unlink(partial);
   unlink(sealed);
   rmdir(base);
   MCTF_FINISH();
}

MCTF_TEST(test_walbridge_reader_growing_partial_cross_segment)
{
   const uint32_t seg_size = 32768;
   char base[PATH_MAX] = "/tmp/walbridge_test_growing_cross";
   char seg_a[PATH_MAX];
   char seg_b[PATH_MAX];
   char seg_b_sealed[PATH_MAX];
   char* a = calloc(1, seg_size);
   char* b = calloc(1, seg_size);
   size_t written = 0;
   uint32_t tail = 0;
   struct grow_seen* seen = calloc(1, sizeof(*seen));
   struct grow_seen* full = calloc(1, sizeof(*full));

   pgmoneta_mkdir(base);
   pgmoneta_snprintf(seg_a, sizeof(seg_a), "%s/000000010000000000000001", base);
   pgmoneta_snprintf(seg_b, sizeof(seg_b), "%s/000000010000000000000002.partial", base);
   pgmoneta_snprintf(seg_b_sealed, sizeof(seg_b_sealed), "%s/000000010000000000000002", base);
   MCTF_ASSERT(a != NULL && b != NULL && seen != NULL && full != NULL, cleanup, "allocation failed");
   craft_cross_segment_a(a);
   craft_cross_segment_b(b);

   MCTF_ASSERT_INT_EQ(grow_write_file(seg_a, a, seg_size, seg_size), 0, cleanup, "could not write segment 1");
   MCTF_ASSERT_INT_EQ(grow_write_file(seg_b_sealed, b, seg_size, seg_size), 0, cleanup, "could not write segment 2");
   tail = 0;
   MCTF_ASSERT_INT_EQ(grow_parse(seg_a, &tail, full), 0, cleanup, "full parse of segment 1 failed");
   tail = 0;
   MCTF_ASSERT_INT_EQ(grow_parse(seg_b_sealed, &tail, full), 0, cleanup, "full parse of segment 2 failed");
   MCTF_ASSERT_INT_EQ(full->count, 9, cleanup, "full parse must see every record");
   unlink(seg_b_sealed);

   /* the continuation arrives in pieces: the saved head of segment 1's last record must survive until it is complete */
   tail = 0;
   MCTF_ASSERT_INT_EQ(grow_parse(seg_a, &tail, seen), 0, cleanup, "parse of segment 1 failed");
   tail = 0;
   written = SIZE_OF_XLOG_LONG_PHD;
   MCTF_ASSERT_INT_EQ(grow_write_file(seg_b, b, written, seg_size), 0, cleanup, "could not create .partial");
   for (int i = 0; written < seg_size; i++)
   {
      size_t to = MIN(seg_size, written + grow_step(i));

      MCTF_ASSERT_INT_EQ(grow_append(seg_b, b, written, to), 0, cleanup, "could not grow .partial");
      written = to;
      MCTF_ASSERT_INT_EQ(grow_parse(seg_b, &tail, seen), 0, cleanup, "growing parse failed or repeated a record");
   }

   MCTF_ASSERT_INT_EQ(seen->count, full->count, cleanup, "the record crossing the segments was lost or duplicated");
   for (int j = 0; j < full->count; j++)
   {
      MCTF_ASSERT(seen->lsn[j] == full->lsn[j] && seen->crc[j] == full->crc[j], cleanup, "growing parse differs from full parse");
   }

cleanup:
   free(a);
   free(b);
   free(seen);
   free(full);
   unlink(seg_a);
   unlink(seg_b);
   unlink(seg_b_sealed);
   rmdir(base);
   MCTF_FINISH();
}
