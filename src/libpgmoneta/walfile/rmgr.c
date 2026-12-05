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
#include <walfile/pg_control.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>

#include <stdbool.h>

static char*
xlog_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_CHECKPOINT_SHUTDOWN:
         return "CHECKPOINT_SHUTDOWN";
      case XLOG_CHECKPOINT_ONLINE:
         return "CHECKPOINT_ONLINE";
      case XLOG_NOOP:
         return "NOOP";
      case XLOG_NEXTOID:
         return "NEXTOID";
      case XLOG_SWITCH:
         return "SWITCH";
      case XLOG_BACKUP_END:
         return "BACKUP_END";
      case XLOG_PARAMETER_CHANGE:
         return "PARAMETER_CHANGE";
      case XLOG_RESTORE_POINT:
         return "RESTORE_POINT";
      case XLOG_FPW_CHANGE:
         return "FPW_CHANGE";
      case XLOG_END_OF_RECOVERY:
         return "END_OF_RECOVERY";
      case XLOG_OVERWRITE_CONTRECORD:
         return "OVERWRITE_CONTRECORD";
      case XLOG_FPI:
         return "FPI";
      case XLOG_FPI_FOR_HINT:
         return "FPI_FOR_HINT";
      case XLOG_CHECKPOINT_REDO:
         return server_config->version >= 17 ? "CHECKPOINT_REDO" : NULL;
      case XLOG_LOGICAL_DECODING_STATUS_CHANGE:
         return server_config->version >= 19 ? "LOGICAL_DECODING_STATUS_CHANGE" : NULL;
      case XLOG_ASSIGN_LSN:
         return server_config->version >= 19 ? "ASSIGN_LSN" : NULL;
   }
   return NULL;
}

static char*
xact_identify(uint8_t info)
{
   switch (info & XLOG_XACT_OPMASK)
   {
      case XLOG_XACT_COMMIT:
         return "COMMIT";
      case XLOG_XACT_PREPARE:
         return "PREPARE";
      case XLOG_XACT_ABORT:
         return "ABORT";
      case XLOG_XACT_COMMIT_PREPARED:
         return "COMMIT_PREPARED";
      case XLOG_XACT_ABORT_PREPARED:
         return "ABORT_PREPARED";
      case XLOG_XACT_ASSIGNMENT:
         return "ASSIGNMENT";
      case XLOG_XACT_INVALIDATIONS:
         return "INVALIDATION";
   }
   return NULL;
}

static char*
smgr_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_SMGR_CREATE:
         return "CREATE";
      case XLOG_SMGR_TRUNCATE:
         return "TRUNCATE";
   }
   return NULL;
}

static char*
clog_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case CLOG_ZEROPAGE:
         return "ZEROPAGE";
      case CLOG_TRUNCATE:
         return "TRUNCATE";
   }
   return NULL;
}

static char*
dbase_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_DBASE_CREATE_FILE_COPY:
         return "CREATE_FILE_COPY";
      case XLOG_DBASE_CREATE_WAL_LOG:
         return "CREATE_WAL_LOG";
      case XLOG_DBASE_DROP_V17:
         return "DROP";
   }
   return NULL;
}

static char*
tblspc_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_TBLSPC_CREATE:
         return "CREATE";
      case XLOG_TBLSPC_DROP:
         return "DROP";
   }
   return NULL;
}

static char*
multixact_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_MULTIXACT_ZERO_OFF_PAGE:
         return "ZERO_OFF_PAGE";
      case XLOG_MULTIXACT_ZERO_MEM_PAGE:
         return "ZERO_MEM_PAGE";
      case XLOG_MULTIXACT_CREATE_ID:
         return "CREATE_ID";
      case XLOG_MULTIXACT_TRUNCATE_ID:
         return "TRUNCATE_ID";
   }
   return NULL;
}

static char*
relmap_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_RELMAP_UPDATE:
         return "UPDATE";
   }
   return NULL;
}

static char*
standby_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_STANDBY_LOCK:
         return "LOCK";
      case XLOG_RUNNING_XACTS:
         return "RUNNING_XACTS";
      case XLOG_INVALIDATIONS:
         return "INVALIDATIONS";
   }
   return NULL;
}

static char*
heap_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_HEAP_INSERT:
         return "INSERT";
      case XLOG_HEAP_INSERT | XLOG_HEAP_INIT_PAGE:
         return "INSERT+INIT";
      case XLOG_HEAP_DELETE:
         return "DELETE";
      case XLOG_HEAP_UPDATE:
         return "UPDATE";
      case XLOG_HEAP_UPDATE | XLOG_HEAP_INIT_PAGE:
         return "UPDATE+INIT";
      case XLOG_HEAP_HOT_UPDATE:
         return "HOT_UPDATE";
      case XLOG_HEAP_HOT_UPDATE | XLOG_HEAP_INIT_PAGE:
         return "HOT_UPDATE+INIT";
      case XLOG_HEAP_TRUNCATE:
         return "TRUNCATE";
      case XLOG_HEAP_CONFIRM:
         return "HEAP_CONFIRM";
      case XLOG_HEAP_LOCK:
         return "LOCK";
      case XLOG_HEAP_INPLACE:
         return "INPLACE";
   }
   return NULL;
}

static char*
heap2_identify(uint8_t info)
{
   bool v17 = server_config->version >= 17;

   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_HEAP2_PRUNE_ON_ACCESS:
         return v17 ? "PRUNE_ON_ACCESS" : "PRUNE";
      case XLOG_HEAP2_PRUNE_VACUUM_SCAN:
         return v17 ? "PRUNE_VACUUM_SCAN" : "VACUUM";
      case XLOG_HEAP2_PRUNE_VACUUM_CLEANUP:
         return v17 ? "PRUNE_VACUUM_CLEANUP" : "FREEZE_PAGE";
      case XLOG_HEAP2_VISIBLE:
         return server_config->version < 19 ? "VISIBLE" : NULL;
      case XLOG_HEAP2_MULTI_INSERT:
         return "MULTI_INSERT";
      case XLOG_HEAP2_MULTI_INSERT | XLOG_HEAP_INIT_PAGE:
         return "MULTI_INSERT+INIT";
      case XLOG_HEAP2_LOCK_UPDATED:
         return "LOCK_UPDATED";
      case XLOG_HEAP2_NEW_CID:
         return "NEW_CID";
      case XLOG_HEAP2_REWRITE:
         return "REWRITE";
   }
   return NULL;
}

static char*
btree_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_BTREE_INSERT_LEAF:
         return "INSERT_LEAF";
      case XLOG_BTREE_INSERT_UPPER:
         return "INSERT_UPPER";
      case XLOG_BTREE_INSERT_META:
         return "INSERT_META";
      case XLOG_BTREE_SPLIT_L:
         return "SPLIT_L";
      case XLOG_BTREE_SPLIT_R:
         return "SPLIT_R";
      case XLOG_BTREE_INSERT_POST:
         return "INSERT_POST";
      case XLOG_BTREE_DEDUP:
         return "DEDUP";
      case XLOG_BTREE_VACUUM:
         return "VACUUM";
      case XLOG_BTREE_DELETE:
         return "DELETE";
      case XLOG_BTREE_MARK_PAGE_HALFDEAD:
         return "MARK_PAGE_HALFDEAD";
      case XLOG_BTREE_UNLINK_PAGE:
         return "UNLINK_PAGE";
      case XLOG_BTREE_UNLINK_PAGE_META:
         return "UNLINK_PAGE_META";
      case XLOG_BTREE_NEWROOT:
         return "NEWROOT";
      case XLOG_BTREE_REUSE_PAGE:
         return "REUSE_PAGE";
      case XLOG_BTREE_META_CLEANUP:
         return "META_CLEANUP";
   }
   return NULL;
}

static char*
hash_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_HASH_INIT_META_PAGE:
         return "INIT_META_PAGE";
      case XLOG_HASH_INIT_BITMAP_PAGE:
         return "INIT_BITMAP_PAGE";
      case XLOG_HASH_INSERT:
         return "INSERT";
      case XLOG_HASH_ADD_OVFL_PAGE:
         return "ADD_OVFL_PAGE";
      case XLOG_HASH_SPLIT_ALLOCATE_PAGE:
         return "SPLIT_ALLOCATE_PAGE";
      case XLOG_HASH_SPLIT_PAGE:
         return "SPLIT_PAGE";
      case XLOG_HASH_SPLIT_COMPLETE:
         return "SPLIT_COMPLETE";
      case XLOG_HASH_MOVE_PAGE_CONTENTS:
         return "MOVE_PAGE_CONTENTS";
      case XLOG_HASH_SQUEEZE_PAGE:
         return "SQUEEZE_PAGE";
      case XLOG_HASH_DELETE:
         return "DELETE";
      case XLOG_HASH_SPLIT_CLEANUP:
         return "SPLIT_CLEANUP";
      case XLOG_HASH_UPDATE_META_PAGE:
         return "UPDATE_META_PAGE";
      case XLOG_HASH_VACUUM_ONE_PAGE:
         return "VACUUM_ONE_PAGE";
   }
   return NULL;
}

static char*
gin_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_GIN_CREATE_PTREE:
         return "CREATE_PTREE";
      case XLOG_GIN_INSERT:
         return "INSERT";
      case XLOG_GIN_SPLIT:
         return "SPLIT";
      case XLOG_GIN_VACUUM_PAGE:
         return "VACUUM_PAGE";
      case XLOG_GIN_VACUUM_DATA_LEAF_PAGE:
         return "VACUUM_DATA_LEAF_PAGE";
      case XLOG_GIN_DELETE_PAGE:
         return "DELETE_PAGE";
      case XLOG_GIN_UPDATE_META_PAGE:
         return "UPDATE_META_PAGE";
      case XLOG_GIN_INSERT_LISTPAGE:
         return "INSERT_LISTPAGE";
      case XLOG_GIN_DELETE_LISTPAGE:
         return "DELETE_LISTPAGE";
   }
   return NULL;
}

static char*
gist_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_GIST_PAGE_UPDATE:
         return "PAGE_UPDATE";
      case XLOG_GIST_DELETE:
         return "DELETE";
      case XLOG_GIST_PAGE_REUSE:
         return "PAGE_REUSE";
      case XLOG_GIST_PAGE_SPLIT:
         return "PAGE_SPLIT";
      case XLOG_GIST_PAGE_DELETE:
         return "PAGE_DELETE";
      case XLOG_GIST_ASSIGN_LSN:
         return server_config->version < 19 ? "ASSIGN_LSN" : NULL;
   }
   return NULL;
}

static char*
seq_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_SEQ_LOG:
         return "LOG";
   }
   return NULL;
}

static char*
spg_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_SPGIST_ADD_LEAF:
         return "ADD_LEAF";
      case XLOG_SPGIST_MOVE_LEAFS:
         return "MOVE_LEAFS";
      case XLOG_SPGIST_ADD_NODE:
         return "ADD_NODE";
      case XLOG_SPGIST_SPLIT_TUPLE:
         return "SPLIT_TUPLE";
      case XLOG_SPGIST_PICKSPLIT:
         return "PICKSPLIT";
      case XLOG_SPGIST_VACUUM_LEAF:
         return "VACUUM_LEAF";
      case XLOG_SPGIST_VACUUM_ROOT:
         return "VACUUM_ROOT";
      case XLOG_SPGIST_VACUUM_REDIRECT:
         return "VACUUM_REDIRECT";
   }
   return NULL;
}

static char*
brin_identify(uint8_t info)
{
   switch (info & ~XLR_INFO_MASK)
   {
      case XLOG_BRIN_CREATE_INDEX:
         return "CREATE_INDEX";
      case XLOG_BRIN_INSERT:
         return "INSERT";
      case XLOG_BRIN_INSERT | XLOG_BRIN_INIT_PAGE:
         return "INSERT+INIT";
      case XLOG_BRIN_UPDATE:
         return "UPDATE";
      case XLOG_BRIN_UPDATE | XLOG_BRIN_INIT_PAGE:
         return "UPDATE+INIT";
      case XLOG_BRIN_SAMEPAGE_UPDATE:
         return "SAMEPAGE_UPDATE";
      case XLOG_BRIN_REVMAP_EXTEND:
         return "REVMAP_EXTEND";
      case XLOG_BRIN_DESUMMARIZE:
         return "DESUMMARIZE";
   }
   return NULL;
}

static char*
commit_ts_identify(uint8_t info)
{
   switch (info)
   {
      case COMMIT_TS_ZEROPAGE:
         return "ZEROPAGE";
      case COMMIT_TS_TRUNCATE:
         return "TRUNCATE";
   }
   return NULL;
}

static char*
replorigin_identify(uint8_t info)
{
   switch (info)
   {
      case XLOG_REPLORIGIN_SET:
         return "SET";
      case XLOG_REPLORIGIN_DROP:
         return "DROP";
   }
   return NULL;
}

static char*
generic_identify(uint8_t info __attribute__((unused)))
{
   return "Generic";
}

static char*
logicalmsg_identify(uint8_t info)
{
   if ((info & ~XLR_INFO_MASK) == XLOG_LOGICAL_MESSAGE)
   {
      return "MESSAGE";
   }
   return NULL;
}

struct rmgr_data rmgr_table[RM_MAX_ID + 1] = {
   PG_RMGR(RM_XLOG_ID, "XLOG", pgmoneta_wal_xlog_desc, xlog_identify),
   PG_RMGR(RM_XACT_ID, "Transaction", pgmoneta_wal_xact_desc, xact_identify),
   PG_RMGR(RM_SMGR_ID, "Storage", pgmoneta_wal_storage_desc, smgr_identify),
   PG_RMGR(RM_CLOG_ID, "CLOG", pgmoneta_wal_clog_desc, clog_identify),
   PG_RMGR(RM_DBASE_ID, "Database", pgmoneta_wal_database_desc, dbase_identify),
   PG_RMGR(RM_TBLSPC_ID, "Tablespace", pgmoneta_wal_tablespace_desc, tblspc_identify),
   PG_RMGR(RM_MULTIXACT_ID, "MultiXact", pgmoneta_wal_multixact_desc, multixact_identify),
   PG_RMGR(RM_RELMAP_ID, "RelMap", pgmoneta_wal_relmap_desc, relmap_identify),
   PG_RMGR(RM_STANDBY_ID, "Standby", pgmoneta_wal_standby_desc, standby_identify),
   PG_RMGR(RM_HEAP2_ID, "Heap2", pgmoneta_wal_heap2_desc, heap2_identify),
   PG_RMGR(RM_HEAP_ID, "Heap", pgmoneta_wal_heap_desc, heap_identify),
   PG_RMGR(RM_BTREE_ID, "Btree", pgmoneta_wal_btree_desc, btree_identify),
   PG_RMGR(RM_HASH_ID, "Hash", pgmoneta_wal_hash_desc, hash_identify),
   PG_RMGR(RM_GIN_ID, "Gin", pgmoneta_wal_gin_desc, gin_identify),
   PG_RMGR(RM_GIST_ID, "Gist", pgmoneta_wal_gist_desc, gist_identify),
   PG_RMGR(RM_SEQ_ID, "Sequence", pgmoneta_wal_seq_desc, seq_identify),
   PG_RMGR(RM_SPGIST_ID, "SPGist", pgmoneta_wal_spg_desc, spg_identify),
   PG_RMGR(RM_BRIN_ID, "BRIN", pgmoneta_wal_brin_desc, brin_identify),
   PG_RMGR(RM_COMMIT_TS_ID, "CommitTs", pgmoneta_wal_commit_ts_desc, commit_ts_identify),
   PG_RMGR(RM_REPLORIGIN_ID, "ReplicationOrigin", pgmoneta_wal_replorigin_desc, replorigin_identify),
   PG_RMGR(RM_GENERIC_ID, "Generic", pgmoneta_wal_generic_desc, generic_identify),
   PG_RMGR(RM_LOGICALMSG_ID, "LogicalMessage", pgmoneta_wal_logicalmsg_desc, logicalmsg_identify),
};

struct rmgr_summary rmgr_summary_table[RM_MAX_ID + 1] = {
   PG_RMGR_SUMMARY(RM_XLOG_ID, "XLOG", 0),
   PG_RMGR_SUMMARY(RM_XACT_ID, "Transaction", 0),
   PG_RMGR_SUMMARY(RM_SMGR_ID, "Storage", 0),
   PG_RMGR_SUMMARY(RM_CLOG_ID, "CLOG", 0),
   PG_RMGR_SUMMARY(RM_DBASE_ID, "Database", 0),
   PG_RMGR_SUMMARY(RM_TBLSPC_ID, "Tablespace", 0),
   PG_RMGR_SUMMARY(RM_MULTIXACT_ID, "MultiXact", 0),
   PG_RMGR_SUMMARY(RM_RELMAP_ID, "RelMap", 0),
   PG_RMGR_SUMMARY(RM_STANDBY_ID, "Standby", 0),
   PG_RMGR_SUMMARY(RM_HEAP2_ID, "Heap2", 0),
   PG_RMGR_SUMMARY(RM_HEAP_ID, "Heap", 0),
   PG_RMGR_SUMMARY(RM_BTREE_ID, "Btree", 0),
   PG_RMGR_SUMMARY(RM_HASH_ID, "Hash", 0),
   PG_RMGR_SUMMARY(RM_GIN_ID, "Gin", 0),
   PG_RMGR_SUMMARY(RM_GIST_ID, "Gist", 0),
   PG_RMGR_SUMMARY(RM_SEQ_ID, "Sequence", 0),
   PG_RMGR_SUMMARY(RM_SPGIST_ID, "SPGist", 0),
   PG_RMGR_SUMMARY(RM_BRIN_ID, "BRIN", 0),
   PG_RMGR_SUMMARY(RM_COMMIT_TS_ID, "CommitTs", 0),
   PG_RMGR_SUMMARY(RM_REPLORIGIN_ID, "ReplicationOrigin", 0),
   PG_RMGR_SUMMARY(RM_GENERIC_ID, "Generic", 0),
   PG_RMGR_SUMMARY(RM_LOGICALMSG_ID, "LogicalMessage", 0),
};

struct rmgr_stats rmgr_stats_table[RM_MAX_ID + 1] = {
   PG_RMGR_STATS(RM_XLOG_ID, "XLOG"),
   PG_RMGR_STATS(RM_XACT_ID, "Transaction"),
   PG_RMGR_STATS(RM_SMGR_ID, "Storage"),
   PG_RMGR_STATS(RM_CLOG_ID, "CLOG"),
   PG_RMGR_STATS(RM_DBASE_ID, "Database"),
   PG_RMGR_STATS(RM_TBLSPC_ID, "Tablespace"),
   PG_RMGR_STATS(RM_MULTIXACT_ID, "MultiXact"),
   PG_RMGR_STATS(RM_RELMAP_ID, "RelMap"),
   PG_RMGR_STATS(RM_STANDBY_ID, "Standby"),
   PG_RMGR_STATS(RM_HEAP2_ID, "Heap2"),
   PG_RMGR_STATS(RM_HEAP_ID, "Heap"),
   PG_RMGR_STATS(RM_BTREE_ID, "Btree"),
   PG_RMGR_STATS(RM_HASH_ID, "Hash"),
   PG_RMGR_STATS(RM_GIN_ID, "Gin"),
   PG_RMGR_STATS(RM_GIST_ID, "Gist"),
   PG_RMGR_STATS(RM_SEQ_ID, "Sequence"),
   PG_RMGR_STATS(RM_SPGIST_ID, "SPGist"),
   PG_RMGR_STATS(RM_BRIN_ID, "BRIN"),
   PG_RMGR_STATS(RM_COMMIT_TS_ID, "CommitTs"),
   PG_RMGR_STATS(RM_REPLORIGIN_ID, "ReplicationOrigin"),
   PG_RMGR_STATS(RM_GENERIC_ID, "Generic"),
   PG_RMGR_STATS(RM_LOGICALMSG_ID, "LogicalMessage"),
};

char*
pgmoneta_rmgr_get_name(uint8_t rmid)
{
   if (rmgr_table[rmid].name != NULL)
   {
      return rmgr_table[rmid].name;
   }
   /* Unknown or custom (extension-registered) resource manager; no table entry */
   return "unknown";
}

char*
pgmoneta_rmgr_identify(uint8_t rmid, uint8_t info)
{
   if (rmgr_table[rmid].rm_identify == NULL)
   {
      return NULL;
   }
   return rmgr_table[rmid].rm_identify(info);
}
