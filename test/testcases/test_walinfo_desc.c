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
#include <mctf.h>
#include <utils.h>
#include <walfile/pg_control.h>
#include <walfile/relpath.h>
#include <walfile/rmgr.h>
#include <walfile/rm_btree.h>
#include <walfile/rm_clog.h>
#include <walfile/rm_commit_ts.h>
#include <walfile/rm_generic.h>
#include <walfile/rm_gin.h>
#include <walfile/rm_gist.h>
#include <walfile/rm_hash.h>
#include <walfile/rm_heap.h>
#include <walfile/rm_replorigin.h>
#include <walfile/rm_spgist.h>
#include <walfile/rm_standby.h>
#include <walfile/rm_xact.h>
#include <walfile/rm_xlog.h>
#include <walfile/wal_reader.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static struct server test_srv;
static struct server* saved_srv;

static void
use_version(int version)
{
   memset(&test_srv, 0, sizeof(test_srv));
   test_srv.version = version;
   server_config = &test_srv;
}

static void
init_record(struct decoded_xlog_record* record, uint8_t rmid, uint8_t info, void* data, uint32_t len)
{
   memset(record, 0, sizeof(*record));
   record->header.xl_rmid = rmid;
   record->header.xl_info = info;
   record->main_data = data;
   record->main_data_len = len;
   record->max_block_id = -1;
   record->block_size = 8192;
}

static void
set_block_data(struct decoded_xlog_record* record, void* data, uint16_t len)
{
   record->max_block_id = 0;
   record->blocks[0].in_use = true;
   record->blocks[0].has_data = true;
   record->blocks[0].data = data;
   record->blocks[0].data_len = len;
}

MCTF_TEST(test_walinfo_desc_generic_without_main_data)
{
   struct decoded_xlog_record record;
   char* desc = NULL;

   saved_srv = server_config;
   use_version(19);

   init_record(&record, RM_GENERIC_ID, 0, NULL, 0);
   desc = pgmoneta_wal_generic_desc(NULL, &record);
   MCTF_ASSERT(desc == NULL || desc[0] == '\0', cleanup, "generic record without main data must describe as empty");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_spgist_vacuum_redirect)
{
   struct decoded_xlog_record record;
   struct spg_xlog_vacuum_redirect_v16* xlrec = NULL;
   size_t len = offsetof(struct spg_xlog_vacuum_redirect_v16, offsets) + 2 * sizeof(offset_number);
   char* desc = NULL;

   saved_srv = server_config;

   xlrec = calloc(1, len);
   MCTF_ASSERT_PTR_NONNULL(xlrec, cleanup, "allocation failed");
   xlrec->n_to_placeholder = 2;
   xlrec->first_placeholder = 134;
   xlrec->snapshot_conflict_horizon = 713;
   xlrec->offsets[0] = 7;
   xlrec->offsets[1] = 9;

   use_version(19);
   init_record(&record, RM_SPGIST_ID, XLOG_SPGIST_VACUUM_REDIRECT, (char*)xlrec, len);
   desc = pgmoneta_wal_spg_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntoplaceholder: 2, firstplaceholder: 134, snapshotConflictHorizon: 713, isCatalogRel: F",
                      cleanup, "PostgreSQL 19 VACUUM_REDIRECT description");
   free(desc);
   desc = NULL;

   use_version(16);
   desc = pgmoneta_wal_spg_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntoplaceholder: 2, firstplaceholder: 134, snapshotConflictHorizon: 713",
                      cleanup, "PostgreSQL 16 VACUUM_REDIRECT description");

cleanup:
   free(desc);
   free(xlrec);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_identify)
{
   char* desc = NULL;

   saved_srv = server_config;

   use_version(19);
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_HEAP_ID, XLOG_HEAP_INSERT | XLOG_HEAP_INIT_PAGE), "INSERT+INIT",
                      cleanup, "heap insert with init page");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_BTREE_ID, XLOG_BTREE_DEDUP), "DEDUP", cleanup, "btree dedup");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_GIN_ID, XLOG_GIN_UPDATE_META_PAGE), "UPDATE_META_PAGE", cleanup,
                      "gin update meta page");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_SMGR_ID, XLOG_SMGR_CREATE), "CREATE", cleanup, "storage create");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_HEAP2_ID, XLOG_HEAP2_PRUNE_ON_ACCESS), "PRUNE_ON_ACCESS", cleanup,
                      "heap2 0x10 on 19");
   MCTF_ASSERT_PTR_NULL(pgmoneta_rmgr_identify(RM_HEAP2_ID, XLOG_HEAP2_VISIBLE), cleanup,
                        "heap2 VISIBLE does not exist in 19");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_XLOG_ID, XLOG_ASSIGN_LSN), "ASSIGN_LSN", cleanup, "xlog assign lsn");

   desc = enhance_description("", RM_HEAP2_ID, XLOG_HEAP2_VISIBLE);
   MCTF_ASSERT_STR_EQ(desc, "UNKNOWN (40) ", cleanup, "unknown record type");
   free(desc);
   desc = NULL;

   use_version(16);
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_HEAP2_ID, XLOG_HEAP2_PRUNE), "PRUNE", cleanup, "heap2 0x10 on 16");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_HEAP2_ID, XLOG_HEAP2_FREEZE_PAGE), "FREEZE_PAGE", cleanup,
                      "heap2 0x30 on 16");

   use_version(18);
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_HEAP2_ID, XLOG_HEAP2_VISIBLE), "VISIBLE", cleanup, "heap2 0x40 on 18");
   MCTF_ASSERT_STR_EQ(pgmoneta_rmgr_identify(RM_GIST_ID, XLOG_GIST_ASSIGN_LSN), "ASSIGN_LSN", cleanup,
                      "gist assign lsn on 18");
   MCTF_ASSERT_PTR_NULL(pgmoneta_rmgr_identify(RM_XLOG_ID, XLOG_ASSIGN_LSN), cleanup,
                        "xlog assign lsn does not exist before 19");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_fork_name)
{
   MCTF_ASSERT_STR_EQ(pgmoneta_wal_get_fork_name(MAIN_FORKNUM), "main", cleanup, "main fork");
   MCTF_ASSERT_STR_EQ(pgmoneta_wal_get_fork_name(FSM_FORKNUM), "fsm", cleanup, "fsm fork");
   MCTF_ASSERT_STR_EQ(pgmoneta_wal_get_fork_name(VISIBILITYMAP_FORKNUM), "vm", cleanup, "vm fork");
   MCTF_ASSERT_STR_EQ(pgmoneta_wal_get_fork_name(INIT_FORKNUM), "init", cleanup, "init fork");
   MCTF_ASSERT_STR_EQ(pgmoneta_wal_get_fork_name((enum fork_number)7), "unknown", cleanup, "invalid fork");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_heap)
{
   struct decoded_xlog_record record;
   struct xl_heap_insert insert = {.offnum = 2, .flags = 0};
   struct xl_heap_delete del = {.xmax = 273, .offnum = 41, .infobits_set = XLHL_KEYS_UPDATED, .flags = 0};
   struct xl_heap_lock lock = {.locking_xid = 3, .offnum = 34, .infobits_set = XLHL_XMAX_LOCK_ONLY | XLHL_XMAX_EXCL_LOCK, .flags = 0};
   char truncate_buf[sizeof(struct xl_heap_truncate) + 2 * sizeof(oid)];
   struct xl_heap_truncate* truncate = (struct xl_heap_truncate*)truncate_buf;
   char* desc = NULL;

   saved_srv = server_config;

   use_version(19);
   init_record(&record, RM_HEAP_ID, XLOG_HEAP_INSERT, (char*)&insert, sizeof(insert));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "off: 2, flags: 0x00", cleanup, "heap insert on 19");
   free(desc);
   desc = NULL;

   init_record(&record, RM_HEAP_ID, XLOG_HEAP_DELETE, (char*)&del, sizeof(del));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "xmax: 273, off: 41, infobits: [KEYS_UPDATED], flags: 0x00", cleanup, "heap delete on 19");
   free(desc);
   desc = NULL;

   init_record(&record, RM_HEAP_ID, XLOG_HEAP_LOCK, (char*)&lock, sizeof(lock));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "xmax: 3, off: 34, infobits: [LOCK_ONLY, EXCL_LOCK], flags: 0x00", cleanup, "heap lock on 19");
   free(desc);
   desc = NULL;

   memset(truncate_buf, 0, sizeof(truncate_buf));
   truncate->nrelids = 2;
   truncate->flags = XLH_TRUNCATE_CASCADE | XLH_TRUNCATE_RESTART_SEQS;
   truncate->relids[0] = 16510;
   truncate->relids[1] = 16511;
   init_record(&record, RM_HEAP_ID, XLOG_HEAP_TRUNCATE, truncate_buf, sizeof(truncate_buf));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "flags: [CASCADE, RESTART_SEQS], nrelids: 2, relids: [16510, 16511]", cleanup,
                      "heap truncate on 19");
   free(desc);
   desc = NULL;

   use_version(15);
   init_record(&record, RM_HEAP_ID, XLOG_HEAP_INSERT, (char*)&insert, sizeof(insert));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "off 2 flags 0x00", cleanup, "heap insert on 15");
   free(desc);
   desc = NULL;

   init_record(&record, RM_HEAP_ID, XLOG_HEAP_LOCK, (char*)&lock, sizeof(lock));
   desc = pgmoneta_wal_heap_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "off 34: xid 3: flags 0x00 LOCK_ONLY EXCL_LOCK ", cleanup, "heap lock on 15");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_heap2_prune_plans)
{
   struct decoded_xlog_record record;
   char main_data[sizeof(uint16_t) + sizeof(transaction_id)];
   uint16_t flags = XLHP_HAS_CONFLICT_HORIZON | XLHP_HAS_FREEZE_PLANS | XLHP_VM_ALL_VISIBLE | XLHP_VM_ALL_FROZEN;
   transaction_id horizon = 616;
   char block[64];
   struct xlhp_freeze_plans* plans = (struct xlhp_freeze_plans*)block;
   offset_number* offsets = NULL;
   char* desc = NULL;

   saved_srv = server_config;
   use_version(19);

   memcpy(main_data, &flags, sizeof(flags));
   memcpy(main_data + sizeof(flags), &horizon, sizeof(horizon));

   memset(block, 0, sizeof(block));
   plans->nplans = 1;
   plans->plans[0].xmax = 0;
   plans->plans[0].t_infomask = 2819;
   plans->plans[0].t_infomask2 = 31;
   plans->plans[0].ntuples = 2;
   offsets = (offset_number*)((char*)plans->plans + sizeof(struct xlhp_freeze_plan));
   offsets[0] = 1;
   offsets[1] = 2;

   init_record(&record, RM_HEAP2_ID, XLOG_HEAP2_PRUNE_VACUUM_SCAN, main_data, sizeof(main_data));
   set_block_data(&record, block, sizeof(block));
   desc = pgmoneta_wal_heap2_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc,
                      "snapshotConflictHorizon: 616, isCatalogRel: F, vm_flags: 0x03, nplans: 1, nredirected: 0, ndead: 0, "
                      "nunused: 0, plans: [{ xmax: 0, infomask: 2819, infomask2: 31, ntuples: 2, offsets: [1, 2] }]",
                      cleanup, "heap2 prune with a freeze plan on 19");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_heap2_multi_insert)
{
   struct decoded_xlog_record record;
   char buf[offsetof(struct xl_heap_multi_insert, offsets) + 2 * sizeof(offset_number)];
   struct xl_heap_multi_insert* xlrec = (struct xl_heap_multi_insert*)buf;
   char tuple_data[4] = {0};
   char* desc = NULL;

   saved_srv = server_config;
   use_version(19);

   memset(buf, 0, sizeof(buf));
   xlrec->ntuples = 2;
   xlrec->flags = XLH_INSERT_ALL_FROZEN_SET;
   xlrec->offsets[0] = 5;
   xlrec->offsets[1] = 6;

   init_record(&record, RM_HEAP2_ID, XLOG_HEAP2_MULTI_INSERT, buf, sizeof(buf));
   set_block_data(&record, tuple_data, sizeof(tuple_data));
   desc = pgmoneta_wal_heap2_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntuples: 2, flags: 0x20, vm_flags: 0x03, offsets: [5, 6]", cleanup,
                      "heap2 multi insert on 19");
   free(desc);
   desc = NULL;

   use_version(15);
   desc = pgmoneta_wal_heap2_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "2 tuples flags 0x20", cleanup, "heap2 multi insert on 15");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_standby)
{
   struct decoded_xlog_record record;
   char buf[sizeof(struct xl_running_xacts_v18) + sizeof(transaction_id)];
   struct xl_running_xacts_v18* xlrec = (struct xl_running_xacts_v18*)buf;
   union shared_invalidation_message msg;
   char* desc = NULL;

   saved_srv = server_config;
   use_version(19);

   memset(buf, 0, sizeof(buf));
   xlrec->xcnt = 1;
   xlrec->next_xid = 655;
   xlrec->latest_completed_xid = 653;
   xlrec->oldest_running_xid = 654;
   xlrec->xids[0] = 654;

   init_record(&record, RM_STANDBY_ID, XLOG_RUNNING_XACTS, buf, sizeof(buf));
   desc = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "nextXid 655 latestCompletedXid 653 oldestRunningXid 654; 1 xacts: 654", cleanup,
                      "running xacts on 19");
   free(desc);
   desc = NULL;

   memset(&msg, 0, sizeof(msg));
   msg.rc.id = SHAREDINVALRELCACHE_ID;
   msg.rc.rel_id = 3118;
   desc = pgmoneta_wal_standby_desc_invalidations(NULL, 1, &msg, 1, 1663, true);
   MCTF_ASSERT_STR_EQ(desc, "; relcache init file inval dbid 1 tsid 1663; inval msgs: relcache 3118", cleanup,
                      "invalidation description");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_btree)
{
   struct decoded_xlog_record record;
   struct xl_btree_unlink_page_v14 unlink;
   struct xl_btree_newroot newroot;
   char* desc = NULL;

   saved_srv = server_config;

   memset(&unlink, 0, sizeof(unlink));
   unlink.leftsib = 4;
   unlink.rightsib = 6;
   unlink.safexid.value = 693;
   unlink.leafleftsib = 4;
   unlink.leafrightsib = 6;
   unlink.leaftopparent = 4294967295U;

   use_version(19);
   init_record(&record, RM_BTREE_ID, XLOG_BTREE_UNLINK_PAGE, (char*)&unlink, sizeof(unlink));
   desc = pgmoneta_wal_btree_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "left: 4, right: 6, level: 0, safexid: 0:693, leafleft: 4, leafright: 6, leaftopparent: 4294967295",
                      cleanup, "btree unlink page on 19");
   free(desc);
   desc = NULL;

   use_version(15);
   desc = pgmoneta_wal_btree_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "left 4; right 6; level 0; safexid 0:693; leafleft 4; leafright 6; leaftopparent 4294967295",
                      cleanup, "btree unlink page on 15");
   free(desc);
   desc = NULL;

   memset(&newroot, 0, sizeof(newroot));
   newroot.level = 1;
   init_record(&record, RM_BTREE_ID, XLOG_BTREE_NEWROOT, (char*)&newroot, sizeof(newroot));
   desc = pgmoneta_wal_btree_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "lev 1", cleanup, "btree new root on 15");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_gin_and_hash)
{
   struct decoded_xlog_record record;
   struct gin_xlog_update_meta meta;
   struct xl_hash_squeeze_page squeeze;
   char* desc = NULL;

   saved_srv = server_config;

   memset(&meta, 0, sizeof(meta));
   meta.ntuples = 3;
   meta.prevTail = InvalidBlockNumber;
   meta.newRightlink = 12;

   use_version(19);
   init_record(&record, RM_GIN_ID, XLOG_GIN_UPDATE_META_PAGE, (char*)&meta, sizeof(meta));
   desc = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntuples: 3 newRightlink: 12", cleanup, "gin update meta page on 19");
   free(desc);
   desc = NULL;

   use_version(18);
   desc = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(desc == NULL || desc[0] == '\0', cleanup, "gin update meta page has no description before 19");
   free(desc);
   desc = NULL;

   memset(&squeeze, 0, sizeof(squeeze));
   squeeze.prevblkno = 2;
   squeeze.nextblkno = InvalidBlockNumber;
   squeeze.ntups = 30;
   squeeze.is_prim_bucket_same_wrt = true;
   squeeze.is_prev_bucket_same_wrt = true;

   use_version(19);
   init_record(&record, RM_HASH_ID, XLOG_HASH_SQUEEZE_PAGE, (char*)&squeeze, sizeof(squeeze));
   desc = pgmoneta_wal_hash_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "prevblkno 2, nextblkno 4294967295, ntups 30, is_primary T, is_previous T", cleanup,
                      "hash squeeze page on 19");
   free(desc);
   desc = NULL;

   use_version(18);
   desc = pgmoneta_wal_hash_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "prevblkno 2, nextblkno 4294967295, ntups 30, is_primary T", cleanup,
                      "hash squeeze page on 18");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_checkpoint)
{
   struct decoded_xlog_record record;
   struct check_point_v19 cp19;
   struct check_point_v17 cp17;
   struct check_point_v13 cp15;
   char* desc = NULL;

   saved_srv = server_config;

   memset(&cp19, 0, sizeof(cp19));
   cp19.redo = 0x174D420;
   use_version(19);
   init_record(&record, RM_XLOG_ID, XLOG_CHECKPOINT_ONLINE, (char*)&cp19, sizeof(cp19));
   desc = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "checkpoint was not described");
   MCTF_ASSERT(strncmp(desc, "redo 0/0174D420; ", 17) == 0, cleanup, "redo LSN is zero padded on 19: %s", desc);
   MCTF_ASSERT(pgmoneta_ends_with(desc, "oldest running xid 0; online"), cleanup, "checkpoint kind on 19: %s", desc);
   free(desc);
   desc = NULL;

   memset(&cp17, 0, sizeof(cp17));
   cp17.redo = 0x174D420;
   use_version(17);
   init_record(&record, RM_XLOG_ID, XLOG_CHECKPOINT_SHUTDOWN, (char*)&cp17, sizeof(cp17));
   desc = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "checkpoint was not described");
   MCTF_ASSERT(strncmp(desc, "redo 0/174D420; ", 16) == 0, cleanup, "redo LSN is not padded on 17: %s", desc);
   MCTF_ASSERT(pgmoneta_ends_with(desc, "oldest running xid 0; shutdown"), cleanup, "checkpoint kind on 17: %s", desc);
   free(desc);
   desc = NULL;

   memset(&cp15, 0, sizeof(cp15));
   cp15.redo = 0x174BA50;
   cp15.this_timeline_id = 1;
   cp15.prev_timeline_id = 1;
   cp15.full_page_writes = true;
   cp15.next_xid.value = 717;
   cp15.next_oid = 20192;
   cp15.next_multi = 1;
   cp15.oldest_xid = 716;
   cp15.oldest_xid_db = 1;
   cp15.oldest_multi = 1;
   cp15.oldest_multi_db = 1;
   cp15.time = 1764748800;
   cp15.oldest_active_xid = 716;
   use_version(15);
   init_record(&record, RM_XLOG_ID, XLOG_CHECKPOINT_ONLINE, (char*)&cp15, sizeof(cp15));
   desc = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "redo 0/174BA50; tli 1; prev tli 1; fpw true; xid 0:717; oid 20192; multi 1; offset 0; "
                            "oldest xid 716 in DB 1; oldest multi 1 in DB 1; oldest/newest commit timestamp xid: 0/0; "
                            "oldest running xid 716; online",
                      cleanup, "checkpoint on 15");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_replorigin_lsn)
{
   struct decoded_xlog_record record;
   struct xl_replorigin_set set;
   char* desc = NULL;

   saved_srv = server_config;

   memset(&set, 0, sizeof(set));
   set.remote_lsn = 0x1ABCD;
   set.node_id = 1;

   use_version(19);
   init_record(&record, RM_REPLORIGIN_ID, XLOG_REPLORIGIN_SET, (char*)&set, sizeof(set));
   desc = pgmoneta_wal_replorigin_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "set 1; lsn 0/0001ABCD; force: 0", cleanup, "replication origin on 19");
   free(desc);
   desc = NULL;

   use_version(18);
   desc = pgmoneta_wal_replorigin_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "set 1; lsn 0/1ABCD; force: 0", cleanup, "replication origin on 18");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_xact_prepare_gid)
{
   struct decoded_xlog_record record;
   size_t header = MAXALIGN(sizeof(struct xl_xact_prepare_v15));
   char* buf = NULL;
   struct xl_xact_prepare_v15* xlrec = NULL;
   char* desc = NULL;

   saved_srv = server_config;
   use_version(19);

   buf = calloc(1, header + MAXALIGN(3));
   MCTF_ASSERT_PTR_NONNULL(buf, cleanup, "allocation failed");
   xlrec = (struct xl_xact_prepare_v15*)buf;
   xlrec->gidlen = 3;
   memcpy(buf + header, "p1", 3);

   init_record(&record, RM_XACT_ID, XLOG_XACT_PREPARE, buf, header + MAXALIGN(3));
   desc = pgmoneta_wal_xact_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(desc, cleanup, "prepare was not described");
   MCTF_ASSERT(strncmp(desc, "gid p1: ", 8) == 0, cleanup, "prepare gid: %s", desc);

cleanup:
   free(desc);
   free(buf);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_xact_dropped_stats)
{
   struct decoded_xlog_record record;
   char buf[sizeof(timestamp_tz) + sizeof(uint32_t) + sizeof(int) + 4 * sizeof(uint32_t)];
   uint32_t xinfo = XACT_XINFO_HAS_DROPPED_STATS;
   int nitems = 1;
   uint32_t item[4] = {2, 16384, 16450, 1};
   char* desc = NULL;

   saved_srv = server_config;

   memset(buf, 0, sizeof(buf));
   memcpy(buf + sizeof(timestamp_tz), &xinfo, sizeof(xinfo));
   memcpy(buf + sizeof(timestamp_tz) + sizeof(xinfo), &nitems, sizeof(nitems));
   memcpy(buf + sizeof(timestamp_tz) + sizeof(xinfo) + sizeof(nitems), item, sizeof(item));

   use_version(19);
   init_record(&record, RM_XACT_ID, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, buf, sizeof(buf));
   desc = pgmoneta_wal_xact_desc(NULL, &record);
   MCTF_ASSERT(desc != NULL && pgmoneta_ends_with(desc, "; dropped stats: 2/16384/4294983746"), cleanup,
               "64-bit dropped stats object id on 19: %s", desc != NULL ? desc : "<null>");
   free(desc);
   desc = NULL;

   use_version(17);
   init_record(&record, RM_XACT_ID, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, buf, sizeof(buf) - sizeof(uint32_t));
   desc = pgmoneta_wal_xact_desc(NULL, &record);
   MCTF_ASSERT(desc != NULL && pgmoneta_ends_with(desc, "; dropped stats: 2/16384/16450"), cleanup,
               "32-bit dropped stats object id on 17: %s", desc != NULL ? desc : "<null>");

cleanup:
   free(desc);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_tablespace_relation_path)
{
   char* path = NULL;

   saved_srv = server_config;

   use_version(19);
   path = pgmoneta_wal_get_relation_path(16384, 16474, 16475, INVALID_BACKEND_ID, MAIN_FORKNUM);
   MCTF_ASSERT_STR_EQ(path, "pg_tblspc/16474/PG_19_202610061/16384/16475", cleanup, "tablespace path on 19");
   free(path);
   path = NULL;

   use_version(15);
   path = pgmoneta_wal_get_relation_path(16384, 16474, 16475, INVALID_BACKEND_ID, FSM_FORKNUM);
   MCTF_ASSERT_STR_EQ(path, "pg_tblspc/16474/PG_15_202209061/16384/16475_fsm", cleanup, "tablespace path on 15");

cleanup:
   free(path);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_slru_truncate)
{
   struct decoded_xlog_record record;
   char* data = NULL;
   char* desc = NULL;
   int64_t pageno64 = 5;
   int pageno32 = 5;
   uint32_t xid = 1234;
   uint32_t db = 5;

   saved_srv = server_config;

   data = malloc(16);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");

   use_version(19);
   memcpy(data, &pageno64, 8);
   memcpy(data + 8, &xid, 4);
   memcpy(data + 12, &db, 4);
   init_record(&record, RM_CLOG_ID, CLOG_TRUNCATE, data, 16);
   desc = pgmoneta_wal_clog_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "page 5; oldestXact 1234", cleanup, "clog truncate on 19");
   free(desc);
   desc = NULL;

   init_record(&record, RM_COMMIT_TS_ID, COMMIT_TS_TRUNCATE, data, 12);
   desc = pgmoneta_wal_commit_ts_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "pageno 5, oldestXid 1234", cleanup, "commit_ts truncate on 19");
   free(desc);
   desc = NULL;

   use_version(15);
   memcpy(data, &pageno32, 4);
   memcpy(data + 4, &xid, 4);
   memcpy(data + 8, &db, 4);
   init_record(&record, RM_CLOG_ID, CLOG_TRUNCATE, data, 12);
   desc = pgmoneta_wal_clog_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "page 5; oldestXact 1234", cleanup, "clog truncate on 15");
   free(desc);
   desc = NULL;

   init_record(&record, RM_COMMIT_TS_ID, COMMIT_TS_TRUNCATE, data, 8);
   desc = pgmoneta_wal_commit_ts_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "pageno 5, oldestXid 1234", cleanup, "commit_ts truncate on 15");

cleanup:
   free(desc);
   free(data);
   server_config = saved_srv;
   MCTF_FINISH();
}

MCTF_TEST(test_walinfo_desc_gist_and_hash_delete)
{
   struct decoded_xlog_record record;
   char* data = NULL;
   char* desc = NULL;
   uint32_t xid = 700;
   uint16_t n = 2;
   int n32 = 2;
   uint16_t offsets[2] = {3, 4};

   saved_srv = server_config;

   data = calloc(1, 12);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "allocation failed");
   memcpy(data, &xid, 4);
   memcpy(data + 4, &n, 2);
   data[6] = 1;
   memcpy(data + 8, offsets, sizeof(offsets));

   use_version(19);
   init_record(&record, RM_GIST_ID, XLOG_GIST_DELETE, data, 12);
   desc = pgmoneta_wal_gist_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "delete: snapshotConflictHorizon 700, nitems: 2, isCatalogRel T", cleanup, "gist delete on 19");
   free(desc);
   desc = NULL;

   init_record(&record, RM_HASH_ID, XLOG_HASH_VACUUM_ONE_PAGE, data, 12);
   desc = pgmoneta_wal_hash_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntuples 2, snapshotConflictHorizon 700, isCatalogRel T", cleanup, "hash vacuum one page on 19");
   free(desc);
   desc = NULL;

   use_version(16);
   init_record(&record, RM_GIST_ID, XLOG_GIST_DELETE, data, 12);
   desc = pgmoneta_wal_gist_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "delete: snapshotConflictHorizon 700, nitems: 2", cleanup, "gist delete on 16");
   free(desc);
   desc = NULL;

   use_version(15);
   init_record(&record, RM_GIST_ID, XLOG_GIST_DELETE, data, 6);
   desc = pgmoneta_wal_gist_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "delete: latestRemovedXid 700, nitems: 2", cleanup, "gist delete on 15");
   free(desc);
   desc = NULL;

   memcpy(data + 4, &n32, 4);
   init_record(&record, RM_HASH_ID, XLOG_HASH_VACUUM_ONE_PAGE, data, 8);
   desc = pgmoneta_wal_hash_desc(NULL, &record);
   MCTF_ASSERT_STR_EQ(desc, "ntuples 2, latestRemovedXid 700", cleanup, "hash vacuum one page on 15");

cleanup:
   free(desc);
   free(data);
   server_config = saved_srv;
   MCTF_FINISH();
}
