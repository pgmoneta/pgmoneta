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
#include <utils.h>
#include <walfile/rm_heap.h>
#include <walfile/rm_standby.h>
#include <walfile/wal_reader.h>
#include <wal.h>

/* system */
#include <assert.h>
#include <stdbool.h>
#include <string.h>

struct xl_heap_freeze_page*
pgmoneta_wal_create_xl_heap_freeze_page(void)
{
   struct xl_heap_freeze_page* wrapper = malloc(sizeof(struct xl_heap_freeze_page));

   if (server_config->version >= 16)
   {
      wrapper->parse = pgmoneta_wal_parse_xl_heap_freeze_page_v16;
      wrapper->format = pgmoneta_wal_format_xl_heap_freeze_page_v16;
   }
   else
   {
      wrapper->parse = pgmoneta_wal_parse_xl_heap_freeze_page_v15;
      wrapper->format = pgmoneta_wal_format_xl_heap_freeze_page_v15;
   }

   return wrapper;
}

/**
 * Parses a version 15 xl_heap_freeze_page structure.
 */
void
pgmoneta_wal_parse_xl_heap_freeze_page_v15(struct xl_heap_freeze_page* wrapper, void* rec)
{
   char* ptr = (char*)rec;
   memcpy(&wrapper->data.v15.cutoff_xid, ptr, sizeof(transaction_id));
   ptr += sizeof(transaction_id);
   memcpy(&wrapper->data.v15.ntuples, ptr, sizeof(uint16_t));
}

/**
 * Parses a version 16 xl_heap_freeze_page structure.
 */
void
pgmoneta_wal_parse_xl_heap_freeze_page_v16(struct xl_heap_freeze_page* wrapper, void* rec)
{
   char* ptr = (char*)rec;
   memcpy(&wrapper->data.v16.snapshot_conflict_horizon, ptr, sizeof(transaction_id));
   ptr += sizeof(transaction_id);
   memcpy(&wrapper->data.v16.nplans, ptr, sizeof(uint16_t));
   ptr += sizeof(uint16_t);
   memcpy(&wrapper->data.v16.is_catalog_rel, ptr, sizeof(bool));
}

/**
 * Formats a version 15 xl_heap_freeze_page structure.
 */
char*
pgmoneta_wal_format_xl_heap_freeze_page_v15(struct xl_heap_freeze_page* wrapper, char* buf)
{
   struct xl_heap_freeze_page_v15* xlrec = &wrapper->data.v15;
   buf = pgmoneta_format_and_append(buf, "cutoff xid %u ntuples %u",
                                    xlrec->cutoff_xid, xlrec->ntuples);
   return buf;
}

/**
 * Formats a version 16 xl_heap_freeze_page structure.
 */
char*
pgmoneta_wal_format_xl_heap_freeze_page_v16(struct xl_heap_freeze_page* wrapper, char* buf)
{
   struct xl_heap_freeze_page_v16* xlrec = &wrapper->data.v16;
   buf = pgmoneta_format_and_append(buf, "snapshotConflictHorizon: %u, nplans: %u",
                                    xlrec->snapshot_conflict_horizon, xlrec->nplans);
   return buf;
}

static char*
out_infobits(char* buf, uint8_t infobits)
{
   if (infobits & XLHL_XMAX_IS_MULTI)
   {
      buf = pgmoneta_format_and_append(buf, "IS_MULTI ");
   }
   if (infobits & XLHL_XMAX_LOCK_ONLY)
   {
      buf = pgmoneta_format_and_append(buf, "LOCK_ONLY ");
   }
   if (infobits & XLHL_XMAX_EXCL_LOCK)
   {
      buf = pgmoneta_format_and_append(buf, "EXCL_LOCK ");
   }
   if (infobits & XLHL_XMAX_KEYSHR_LOCK)
   {
      buf = pgmoneta_format_and_append(buf, "KEYSHR_LOCK ");
   }
   if (infobits & XLHL_KEYS_UPDATED)
   {
      buf = pgmoneta_format_and_append(buf, "KEYS_UPDATED ");
   }
   return buf;
}

static char*
infobits_desc(char* buf, uint8_t infobits, char* keyname)
{
   bool first = true;
   const struct
   {
      uint8_t bit;
      char* name;
   } bits[] = {
      {XLHL_XMAX_IS_MULTI, "IS_MULTI"},
      {XLHL_XMAX_LOCK_ONLY, "LOCK_ONLY"},
      {XLHL_XMAX_EXCL_LOCK, "EXCL_LOCK"},
      {XLHL_XMAX_KEYSHR_LOCK, "KEYSHR_LOCK"},
      {XLHL_KEYS_UPDATED, "KEYS_UPDATED"},
   };

   buf = pgmoneta_format_and_append(buf, "%s: [", keyname);
   for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++)
   {
      if (infobits & bits[i].bit)
      {
         buf = pgmoneta_format_and_append(buf, "%s%s", first ? "" : ", ", bits[i].name);
         first = false;
      }
   }
   return pgmoneta_format_and_append(buf, "]");
}

static char*
truncate_flags_desc(char* buf, uint8_t flags)
{
   bool cascade = (flags & XLH_TRUNCATE_CASCADE) != 0;
   bool restart = (flags & XLH_TRUNCATE_RESTART_SEQS) != 0;

   return pgmoneta_format_and_append(buf, "flags: [%s%s%s]",
                                     cascade ? "CASCADE" : "",
                                     cascade && restart ? ", " : "",
                                     restart ? "RESTART_SEQS" : "");
}

static char* plan_elem_desc(char* buf, void* plan, void* data);

static char*
heap_desc_v15(char* buf, uint8_t info, char* rec)
{
   if (info == XLOG_HEAP_INSERT)
   {
      struct xl_heap_insert* xlrec = (struct xl_heap_insert*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u flags 0x%02X", xlrec->offnum, xlrec->flags);
   }
   else if (info == XLOG_HEAP_DELETE)
   {
      struct xl_heap_delete* xlrec = (struct xl_heap_delete*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u flags 0x%02X ", xlrec->offnum, xlrec->flags);
      buf = out_infobits(buf, xlrec->infobits_set);
   }
   else if (info == XLOG_HEAP_UPDATE || info == XLOG_HEAP_HOT_UPDATE)
   {
      struct xl_heap_update* xlrec = (struct xl_heap_update*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u xmax %u flags 0x%02X ",
                                       xlrec->old_offnum, xlrec->old_xmax, xlrec->flags);
      buf = out_infobits(buf, xlrec->old_infobits_set);
      buf = pgmoneta_format_and_append(buf, "; new off %u xmax %u",
                                       xlrec->new_offnum, xlrec->new_xmax);
   }
   else if (info == XLOG_HEAP_TRUNCATE)
   {
      struct xl_heap_truncate* xlrec = (struct xl_heap_truncate*)rec;

      if (xlrec->flags & XLH_TRUNCATE_CASCADE)
      {
         buf = pgmoneta_format_and_append(buf, "cascade ");
      }
      if (xlrec->flags & XLH_TRUNCATE_RESTART_SEQS)
      {
         buf = pgmoneta_format_and_append(buf, "restart_seqs ");
      }
      buf = pgmoneta_format_and_append(buf, "nrelids %u relids", xlrec->nrelids);
      for (uint32_t i = 0; i < xlrec->nrelids; i++)
      {
         buf = pgmoneta_format_and_append(buf, " %u", xlrec->relids[i]);
      }
   }
   else if (info == XLOG_HEAP_CONFIRM)
   {
      struct xl_heap_confirm* xlrec = (struct xl_heap_confirm*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u", xlrec->offnum);
   }
   else if (info == XLOG_HEAP_LOCK)
   {
      struct xl_heap_lock* xlrec = (struct xl_heap_lock*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u: xid %u: flags 0x%02X ",
                                       xlrec->offnum, xlrec->locking_xid, xlrec->flags);
      buf = out_infobits(buf, xlrec->infobits_set);
   }
   else if (info == XLOG_HEAP_INPLACE)
   {
      struct xl_heap_inplace* xlrec = (struct xl_heap_inplace*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u", xlrec->offnum);
   }
   return buf;
}

char*
pgmoneta_wal_heap_desc(char* buf, struct decoded_xlog_record* record)
{
   char* rec = record->main_data;
   uint8_t info = record->header.xl_info & ~XLR_INFO_MASK;

   info &= XLOG_HEAP_OPMASK;

   if (server_config->version < 16)
   {
      return heap_desc_v15(buf, info, rec);
   }

   if (info == XLOG_HEAP_INSERT)
   {
      struct xl_heap_insert* xlrec = (struct xl_heap_insert*)rec;

      buf = pgmoneta_format_and_append(buf, "off: %u, flags: 0x%02X", xlrec->offnum, xlrec->flags);
   }
   else if (info == XLOG_HEAP_DELETE)
   {
      struct xl_heap_delete* xlrec = (struct xl_heap_delete*)rec;

      buf = pgmoneta_format_and_append(buf, "xmax: %u, off: %u, ", xlrec->xmax, xlrec->offnum);
      buf = infobits_desc(buf, xlrec->infobits_set, "infobits");
      buf = pgmoneta_format_and_append(buf, ", flags: 0x%02X", xlrec->flags);
   }
   else if (info == XLOG_HEAP_UPDATE || info == XLOG_HEAP_HOT_UPDATE)
   {
      struct xl_heap_update* xlrec = (struct xl_heap_update*)rec;

      buf = pgmoneta_format_and_append(buf, "old_xmax: %u, old_off: %u, ", xlrec->old_xmax, xlrec->old_offnum);
      buf = infobits_desc(buf, xlrec->old_infobits_set, "old_infobits");
      buf = pgmoneta_format_and_append(buf, ", flags: 0x%02X, new_xmax: %u, new_off: %u",
                                       xlrec->flags, xlrec->new_xmax, xlrec->new_offnum);
   }
   else if (info == XLOG_HEAP_TRUNCATE)
   {
      struct xl_heap_truncate* xlrec = (struct xl_heap_truncate*)rec;

      buf = truncate_flags_desc(buf, xlrec->flags);
      buf = pgmoneta_format_and_append(buf, ", nrelids: %u, relids:", xlrec->nrelids);
      buf = pgmoneta_wal_array_desc(buf, xlrec->relids, sizeof(oid), xlrec->nrelids,
                                    pgmoneta_wal_oid_elem_desc, NULL);
   }
   else if (info == XLOG_HEAP_CONFIRM)
   {
      struct xl_heap_confirm* xlrec = (struct xl_heap_confirm*)rec;

      buf = pgmoneta_format_and_append(buf, "off: %u", xlrec->offnum);
   }
   else if (info == XLOG_HEAP_LOCK)
   {
      struct xl_heap_lock* xlrec = (struct xl_heap_lock*)rec;

      buf = pgmoneta_format_and_append(buf, "xmax: %u, off: %u, ", xlrec->locking_xid, xlrec->offnum);
      buf = infobits_desc(buf, xlrec->infobits_set, "infobits");
      buf = pgmoneta_format_and_append(buf, ", flags: 0x%02X", xlrec->flags);
   }
   else if (info == XLOG_HEAP_INPLACE)
   {
      if (server_config->version >= 18)
      {
         struct xl_heap_inplace_v18* xlrec = (struct xl_heap_inplace_v18*)rec;

         buf = pgmoneta_format_and_append(buf, "off: %u", xlrec->offnum);
         buf = pgmoneta_wal_standby_desc_invalidations(buf, xlrec->nmsgs, xlrec->msgs,
                                                       xlrec->dbId, xlrec->tsId,
                                                       xlrec->relcacheInitFileInval);
      }
      else
      {
         struct xl_heap_inplace* xlrec = (struct xl_heap_inplace*)rec;

         buf = pgmoneta_format_and_append(buf, "off: %u", xlrec->offnum);
      }
   }
   return buf;
}

static char*
heap2_desc_v15(char* buf, uint8_t info, char* rec)
{
   if (info == XLOG_HEAP2_PRUNE)
   {
      struct xl_heap_prune_v16* xlrec = (struct xl_heap_prune_v16*)rec;

      buf = pgmoneta_format_and_append(buf, "latestRemovedXid %u nredirected %u ndead %u",
                                       xlrec->snapshotConflictHorizon, xlrec->nredirected, xlrec->ndead);
   }
   else if (info == XLOG_HEAP2_VACUUM)
   {
      struct xl_heap_vacuum* xlrec = (struct xl_heap_vacuum*)rec;

      buf = pgmoneta_format_and_append(buf, "nunused %u", xlrec->nunused);
   }
   else if (info == XLOG_HEAP2_FREEZE_PAGE)
   {
      struct xl_heap_freeze_page* xlrec = pgmoneta_wal_create_xl_heap_freeze_page();

      xlrec->parse(xlrec, rec);
      buf = xlrec->format(xlrec, buf);
      free(xlrec);
   }
   else if (info == XLOG_HEAP2_VISIBLE)
   {
      struct xl_heap_visible* xlrec = (struct xl_heap_visible*)rec;

      buf = pgmoneta_format_and_append(buf, "cutoff xid %u flags 0x%02X", xlrec->cutoff_xid, xlrec->flags);
   }
   else if (info == XLOG_HEAP2_MULTI_INSERT)
   {
      struct xl_heap_multi_insert* xlrec = (struct xl_heap_multi_insert*)rec;

      buf = pgmoneta_format_and_append(buf, "%d tuples flags 0x%02X", xlrec->ntuples, xlrec->flags);
   }
   else if (info == XLOG_HEAP2_LOCK_UPDATED)
   {
      struct xl_heap_lock_updated* xlrec = (struct xl_heap_lock_updated*)rec;

      buf = pgmoneta_format_and_append(buf, "off %u: xmax %u: flags 0x%02X ",
                                       xlrec->offnum, xlrec->xmax, xlrec->flags);
      buf = out_infobits(buf, xlrec->infobits_set);
   }
   else if (info == XLOG_HEAP2_NEW_CID)
   {
      struct xl_heap_new_cid* xlrec = (struct xl_heap_new_cid*)rec;

      buf = pgmoneta_format_and_append(buf, "rel %u/%u/%u; tid %u/%u",
                                       xlrec->target_node.spcNode, xlrec->target_node.dbNode,
                                       xlrec->target_node.relNode,
                                       ITEM_POINTER_GET_BLOCK_NUMBER(&(xlrec->target_tid)),
                                       ITEM_POINTER_GET_OFFSET_NUMBER(&(xlrec->target_tid)));
      buf = pgmoneta_format_and_append(buf, "; cmin: %u, cmax: %u, combo: %u",
                                       xlrec->cmin, xlrec->cmax, xlrec->combocid);
   }
   return buf;
}

static char*
heap2_prune_v16_desc(char* buf, uint8_t info, char* rec, struct decoded_xlog_record* record)
{
   if (info == XLOG_HEAP2_PRUNE)
   {
      struct xl_heap_prune_v16* xlrec = (struct xl_heap_prune_v16*)rec;

      buf = pgmoneta_format_and_append(buf, "snapshotConflictHorizon: %u, nredirected: %u, ndead: %u",
                                       xlrec->snapshotConflictHorizon, xlrec->nredirected, xlrec->ndead);

      if (XLogRecHasBlockData(record, 0))
      {
         offset_number* redirected = (offset_number*)record->blocks[0].data;
         offset_number* end = (offset_number*)(record->blocks[0].data + record->blocks[0].data_len);
         offset_number* nowdead = redirected + (xlrec->nredirected * 2);
         offset_number* nowunused = nowdead + xlrec->ndead;
         int nunused = (int)(end - nowunused);

         buf = pgmoneta_format_and_append(buf, ", nunused: %d", nunused);
         buf = pgmoneta_format_and_append(buf, ", redirected:");
         buf = pgmoneta_wal_array_desc(buf, redirected, sizeof(offset_number) * 2, xlrec->nredirected,
                                       pgmoneta_wal_redirect_elem_desc, NULL);
         buf = pgmoneta_format_and_append(buf, ", dead:");
         buf = pgmoneta_wal_array_desc(buf, nowdead, sizeof(offset_number), xlrec->ndead,
                                       pgmoneta_wal_offset_elem_desc, NULL);
         buf = pgmoneta_format_and_append(buf, ", unused:");
         buf = pgmoneta_wal_array_desc(buf, nowunused, sizeof(offset_number), nunused,
                                       pgmoneta_wal_offset_elem_desc, NULL);
      }
   }
   else if (info == XLOG_HEAP2_VACUUM)
   {
      struct xl_heap_vacuum* xlrec = (struct xl_heap_vacuum*)rec;

      buf = pgmoneta_format_and_append(buf, "nunused: %u", xlrec->nunused);
      if (XLogRecHasBlockData(record, 0))
      {
         buf = pgmoneta_format_and_append(buf, ", unused:");
         buf = pgmoneta_wal_array_desc(buf, record->blocks[0].data, sizeof(offset_number), xlrec->nunused,
                                       pgmoneta_wal_offset_elem_desc, NULL);
      }
   }
   else if (info == XLOG_HEAP2_FREEZE_PAGE)
   {
      struct xl_heap_freeze_page* xlrec = pgmoneta_wal_create_xl_heap_freeze_page();
      uint16_t nplans;

      xlrec->parse(xlrec, rec);
      buf = xlrec->format(xlrec, buf);
      nplans = xlrec->data.v16.nplans;
      free(xlrec);

      if (XLogRecHasBlockData(record, 0))
      {
         struct xlhp_freeze_plan* plans = (struct xlhp_freeze_plan*)record->blocks[0].data;
         offset_number* offsets = (offset_number*)((char*)plans + nplans * sizeof(struct xlhp_freeze_plan));

         buf = pgmoneta_format_and_append(buf, ", plans:");
         buf = pgmoneta_wal_array_desc(buf, plans, sizeof(struct xlhp_freeze_plan), nplans,
                                       plan_elem_desc, &offsets);
      }
   }
   return buf;
}

static char*
heap2_prune_desc(char* buf, char* rec, uint16_t flags, size_t header_size, struct decoded_xlog_record* record)
{
   if (flags & XLHP_HAS_CONFLICT_HORIZON)
   {
      transaction_id conflict_xid;

      memcpy(&conflict_xid, rec + header_size, sizeof(transaction_id));
      buf = pgmoneta_format_and_append(buf, "snapshotConflictHorizon: %u", conflict_xid);
   }

   buf = pgmoneta_format_and_append(buf, ", isCatalogRel: %c", flags & XLHP_IS_CATALOG_REL ? 'T' : 'F');

   if (server_config->version >= 19 && (flags & XLHP_VM_ALL_VISIBLE))
   {
      uint8_t vmflags = VISIBILITYMAP_ALL_VISIBLE;

      if (flags & XLHP_VM_ALL_FROZEN)
      {
         vmflags |= VISIBILITYMAP_ALL_FROZEN;
      }
      buf = pgmoneta_format_and_append(buf, ", vm_flags: 0x%02X", vmflags);
   }

   if (XLogRecHasBlockData(record, 0))
   {
      offset_number* redirected;
      offset_number* nowdead;
      offset_number* nowunused;
      int nredirected;
      int nunused;
      int ndead;
      int nplans;
      struct xlhp_freeze_plan* plans;
      offset_number* frz_offsets;

      heap_xlog_deserialize_prune_and_freeze(record->blocks[0].data, flags,
                                             &nplans, &plans, &frz_offsets,
                                             &nredirected, &redirected,
                                             &ndead, &nowdead,
                                             &nunused, &nowunused);

      buf = pgmoneta_format_and_append(buf, ", nplans: %u, nredirected: %u, ndead: %u, nunused: %u",
                                       nplans, nredirected, ndead, nunused);

      if (nplans > 0)
      {
         buf = pgmoneta_format_and_append(buf, ", plans:");
         buf = pgmoneta_wal_array_desc(buf, plans, sizeof(struct xlhp_freeze_plan), nplans,
                                       plan_elem_desc, &frz_offsets);
      }
      if (nredirected > 0)
      {
         buf = pgmoneta_format_and_append(buf, ", redirected:");
         buf = pgmoneta_wal_array_desc(buf, redirected, sizeof(offset_number) * 2, nredirected,
                                       pgmoneta_wal_redirect_elem_desc, NULL);
      }
      if (ndead > 0)
      {
         buf = pgmoneta_format_and_append(buf, ", dead:");
         buf = pgmoneta_wal_array_desc(buf, nowdead, sizeof(offset_number), ndead,
                                       pgmoneta_wal_offset_elem_desc, NULL);
      }
      if (nunused > 0)
      {
         buf = pgmoneta_format_and_append(buf, ", unused:");
         buf = pgmoneta_wal_array_desc(buf, nowunused, sizeof(offset_number), nunused,
                                       pgmoneta_wal_offset_elem_desc, NULL);
      }
   }
   return buf;
}

char*
pgmoneta_wal_heap2_desc(char* buf, struct decoded_xlog_record* record)
{
   char* rec = record->main_data;
   uint8_t info = record->header.xl_info & ~XLR_INFO_MASK;

   info &= XLOG_HEAP_OPMASK;

   if (server_config->version < 16)
   {
      return heap2_desc_v15(buf, info, rec);
   }

   if (server_config->version < 17 && (info == XLOG_HEAP2_PRUNE || info == XLOG_HEAP2_VACUUM || info == XLOG_HEAP2_FREEZE_PAGE))
   {
      return heap2_prune_v16_desc(buf, info, rec, record);
   }

   if (info == XLOG_HEAP2_PRUNE_ON_ACCESS || info == XLOG_HEAP2_PRUNE_VACUUM_SCAN || info == XLOG_HEAP2_PRUNE_VACUUM_CLEANUP)
   {
      if (server_config->version >= 19)
      {
         uint16_t flags = ((struct xl_heap_prune_v19*)rec)->flags;

         buf = heap2_prune_desc(buf, rec, flags, SizeOfHeapPruneV19, record);
      }
      else
      {
         uint16_t flags = ((struct xl_heap_prune_v17*)rec)->flags;

         buf = heap2_prune_desc(buf, rec, flags, SizeOfHeapPruneV17, record);
      }
   }
   else if (info == XLOG_HEAP2_VISIBLE)
   {
      if (server_config->version < 19)
      {
         struct xl_heap_visible* xlrec = (struct xl_heap_visible*)rec;

         buf = pgmoneta_format_and_append(buf, "snapshotConflictHorizon: %u, flags: 0x%02X",
                                          xlrec->cutoff_xid, xlrec->flags);
      }
   }
   else if (info == XLOG_HEAP2_MULTI_INSERT)
   {
      struct xl_heap_multi_insert* xlrec = (struct xl_heap_multi_insert*)rec;
      bool isinit = (record->header.xl_info & XLOG_HEAP_INIT_PAGE) != 0;

      buf = pgmoneta_format_and_append(buf, "ntuples: %d, flags: 0x%02X", xlrec->ntuples, xlrec->flags);

      if (server_config->version >= 19 && (xlrec->flags & XLH_INSERT_ALL_FROZEN_SET))
      {
         buf = pgmoneta_format_and_append(buf, ", vm_flags: 0x%02X",
                                          VISIBILITYMAP_ALL_VISIBLE | VISIBILITYMAP_ALL_FROZEN);
      }

      if (XLogRecHasBlockData(record, 0) && !isinit)
      {
         buf = pgmoneta_format_and_append(buf, ", offsets:");
         buf = pgmoneta_wal_array_desc(buf, xlrec->offsets, sizeof(offset_number), xlrec->ntuples,
                                       pgmoneta_wal_offset_elem_desc, NULL);
      }
   }
   else if (info == XLOG_HEAP2_LOCK_UPDATED)
   {
      struct xl_heap_lock_updated* xlrec = (struct xl_heap_lock_updated*)rec;

      buf = pgmoneta_format_and_append(buf, "xmax: %u, off: %u, ", xlrec->xmax, xlrec->offnum);
      buf = infobits_desc(buf, xlrec->infobits_set, "infobits");
      buf = pgmoneta_format_and_append(buf, ", flags: 0x%02X", xlrec->flags);
   }
   else if (info == XLOG_HEAP2_NEW_CID)
   {
      struct xl_heap_new_cid* xlrec = (struct xl_heap_new_cid*)rec;

      buf = pgmoneta_format_and_append(buf, "rel: %u/%u/%u, tid: %u/%u",
                                       xlrec->target_node.spcNode, xlrec->target_node.dbNode,
                                       xlrec->target_node.relNode,
                                       ITEM_POINTER_GET_BLOCK_NUMBER(&(xlrec->target_tid)),
                                       ITEM_POINTER_GET_OFFSET_NUMBER(&(xlrec->target_tid)));
      buf = pgmoneta_format_and_append(buf, ", cmin: %u, cmax: %u, combo: %u",
                                       xlrec->cmin, xlrec->cmax, xlrec->combocid);
   }
   return buf;
}

void
heap_xlog_deserialize_prune_and_freeze(char* cursor, uint16_t flags,
                                       int* nplans, struct xlhp_freeze_plan** plans,
                                       offset_number** frz_offsets,
                                       int* nredirected, offset_number** redirected,
                                       int* ndead, offset_number** nowdead,
                                       int* nunused, offset_number** nowunused)
{
   if (flags & XLHP_HAS_FREEZE_PLANS)
   {
      struct xlhp_freeze_plans* freeze_plans = (struct xlhp_freeze_plans*)cursor;

      *nplans = freeze_plans->nplans;
      assert(*nplans > 0);
      *plans = freeze_plans->plans;

      cursor += offsetof(struct xlhp_freeze_plans, plans);
      cursor += sizeof(struct xlhp_freeze_plan) * *nplans;
   }
   else
   {
      *nplans = 0;
      *plans = NULL;
   }

   if (flags & XLHP_HAS_REDIRECTIONS)
   {
      struct xlhp_prune_items* subrecord = (struct xlhp_prune_items*)cursor;

      *nredirected = subrecord->ntargets;
      assert(*nredirected > 0);
      *redirected = &subrecord->data[0];

      cursor += offsetof(struct xlhp_prune_items, data);
      cursor += sizeof(offset_number[2]) * *nredirected;
   }
   else
   {
      *nredirected = 0;
      *redirected = NULL;
   }

   if (flags & XLHP_HAS_DEAD_ITEMS)
   {
      struct xlhp_prune_items* subrecord = (struct xlhp_prune_items*)cursor;

      *ndead = subrecord->ntargets;
      assert(*ndead > 0);
      *nowdead = subrecord->data;

      cursor += offsetof(struct xlhp_prune_items, data);
      cursor += sizeof(offset_number) * *ndead;
   }
   else
   {
      *ndead = 0;
      *nowdead = NULL;
   }

   if (flags & XLHP_HAS_NOW_UNUSED_ITEMS)
   {
      struct xlhp_prune_items* subrecord = (struct xlhp_prune_items*)cursor;

      *nunused = subrecord->ntargets;
      assert(*nunused > 0);
      *nowunused = subrecord->data;

      cursor += offsetof(struct xlhp_prune_items, data);
      cursor += sizeof(offset_number) * *nunused;
   }
   else
   {
      *nunused = 0;
      *nowunused = NULL;
   }

   *frz_offsets = (offset_number*)cursor;
}

static char*
plan_elem_desc(char* buf, void* plan, void* data)
{
   struct xlhp_freeze_plan new_plan;
   offset_number** offsets = data;

   memcpy(&new_plan, plan, sizeof(new_plan));
   buf = pgmoneta_format_and_append(buf, "{ xmax: %u, infomask: %u, infomask2: %u, ntuples: %u",
                                    new_plan.xmax,
                                    new_plan.t_infomask, new_plan.t_infomask2,
                                    new_plan.ntuples);

   buf = pgmoneta_format_and_append(buf, ", offsets:");
   buf = pgmoneta_wal_array_desc(buf, *offsets, sizeof(offset_number), new_plan.ntuples,
                                 pgmoneta_wal_offset_elem_desc, NULL);

   *offsets += new_plan.ntuples;

   buf = pgmoneta_format_and_append(buf, " }");
   return buf;
}
