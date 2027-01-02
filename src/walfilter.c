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
 */

/* pgmoneta */
#include <aes.h>
#include <achv.h>
#include <aes.h>
#include <cmd.h>
#include <compression.h>
#include <configuration.h>
#include <deque.h>
#include <extraction.h>
#include <info.h>
#include <logging.h>
#include <pgmoneta.h>
#include <shmem.h>
#include <utils.h>
#include <walfile.h>
#include <walfile/pg_control.h>
#include <walfile/rm_btree.h>
#include <walfile/rm_heap.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>
#include <yaml_utils.h>

/* system */
#include <dirent.h>
#include <unistd.h>
#include <err.h>
#include <errno.h>
#include <libgen.h>
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

#define OPERATION_DELETE "DELETE"

/**
 * @struct filtered_tuple
 * A heap tuple that a filtered record made dead. If a later record prunes
 * it, or restores its page from a full-page image, replay brings the
 * filtered change back even though the filtered record itself is a NOOP.
 */
struct filtered_tuple
{
   struct rel_file_locator rlocator; /**< Relation of the tuple */
   enum fork_number forknum;         /**< Fork of the tuple */
   block_number blkno;               /**< Block of the tuple */
   offset_number offnum;             /**< Offset of the tuple */
   transaction_id xmax;              /**< XID that made the tuple dead */
   xlog_rec_ptr lsn;                 /**< LSN of the filtered record */
};

/**
 * @struct filtered_tuples
 * The tuples made dead by all filtered records
 */
struct filtered_tuples
{
   struct filtered_tuple* items; /**< The tuples */
   int count;                    /**< Number of tuples */
   int capacity;                 /**< Allocated number of tuples */
};

int pgmoneta_init_crc32c(uint32_t* crc);
int pgmoneta_create_crc32c_buffer(void* buffer, size_t size, uint32_t* crc);
int pgmoneta_finalize_crc32c(uint32_t* crc);
static int pgmoneta_recalculate_record_crc(struct decoded_xlog_record* record, uint16_t magic);
static char* walfilter_wal_output_name(struct walfile* wf);
static int track_filtered_record(struct filtered_tuples* tracked, struct decoded_xlog_record* rec);
static int check_filter_conflicts(struct filtered_tuples* tracked, int file_count, struct walfile** walfiles);

static void
version(void)
{
   printf("pgmoneta-walfilter %s\n", VERSION);
}

static void
usage(void)
{
   printf("pgmoneta-walfilter %s\n", VERSION);
   printf("  Command line utility to filter PostgreSQL Write-Ahead Log (WAL) files based on user-defined rules\n");
   printf("\n");

   printf("Usage:\n");
   printf("  pgmoneta-walfilter <yaml_config_file> [OPTIONS]\n");
   printf("\n");
   printf("Options:\n");
   printf("  -c, --config CONFIG_PATH  Override configuration file path from YAML\n");
   printf("  -V, --version             Display version information\n");
   printf("  -?, --help                Display help\n");
   printf("\n");
   printf("pgmoneta: %s\n", PGMONETA_HOMEPAGE);
   printf("Report bugs: %s\n", PGMONETA_ISSUES);
}

/**
 * Process and maintain WAL files integrity after filtering
 *
 * @param walfile_count Number of walfiles
 * @param walfiles Array of walfile pointers
 */
void
pgmoneta_process_walfiles(int walfile_count, struct walfile** walfiles)
{
   if (walfiles == NULL || walfile_count <= 0)
   {
      pgmoneta_log_error("No WAL files to process for CRC recalculation\n");
      return;
   }

   pgmoneta_log_debug("Processing %d WAL files for CRC recalculation", walfile_count);

   for (int i = 0; i < walfile_count; i++)
   {
      struct walfile* wf = walfiles[i];

      if (wf == NULL)
      {
         pgmoneta_log_error("WAL file #%d is NULL, skipping", i);
         continue;
      }

      if (wf->records == NULL)
      {
         pgmoneta_log_error("WAL file #%d has no records, skipping", i);
         continue;
      }

      pgmoneta_log_debug("Processing WAL file #%d...", i);

      struct deque_iterator* iter = NULL;
      if (pgmoneta_deque_iterator_create(wf->records, &iter))
      {
         pgmoneta_log_error("Failed to create iterator for WAL file records");
         return;
      }

      while (pgmoneta_deque_iterator_next(iter))
      {
         struct decoded_xlog_record* record = (struct decoded_xlog_record*)iter->value->data;

         if (record == NULL)
         {
            continue;
         }

         // Check if this record was modified (converted to NOOP)
         if (record->header.xl_rmid == RM_XLOG_ID &&
             (record->header.xl_info & ~XLR_INFO_MASK) == XLOG_NOOP)
         {
            if (!pgmoneta_recalculate_record_crc(record, wf->long_phd->std.xlp_magic))
            {
               xlog_rec_ptr prev_lsn = record->lsn;
               if (pgmoneta_deque_iterator_next(iter))
               {
                  record = (struct decoded_xlog_record*)iter->value->data;
                  record->header.xl_prev = prev_lsn;

                  if (pgmoneta_recalculate_record_crc(record, wf->long_phd->std.xlp_magic))
                  {
                     pgmoneta_log_error("Failed to recalculate CRC for record (with updated xl_prev) at LSN %X/%X", LSN_FORMAT_ARGS(record->lsn));
                  }
               }
            }
            else
            {
               pgmoneta_log_error("Failed to recalculate CRC for NOOP record at LSN %X/%X", LSN_FORMAT_ARGS(record->lsn));
            }
         }
      }

      pgmoneta_deque_iterator_destroy(iter);
   }
   pgmoneta_log_debug("WAL files processing completed");
}

/*
 * Recalculate record CRC using the encoded bytes from pgmoneta_wal_encode_xlog_record.
 * Returns 0 on success, 1 on error.
 */
static int
pgmoneta_recalculate_record_crc(struct decoded_xlog_record* record, uint16_t magic)
{
   char* encoded_record = NULL;

   if (record == NULL)
   {
      goto error;
   }

   uint32_t crc = 0;

   if (pgmoneta_init_crc32c(&crc))
   {
      pgmoneta_log_error("Failed to initialize CRC32C");
      goto error;
   }

   /* Ensure header.xl_crc is zero before encoding & CRCing */
   record->header.xl_crc = 0;

   encoded_record = pgmoneta_wal_encode_xlog_record(record, magic, NULL);

   if (encoded_record == NULL)
   {
      pgmoneta_log_error("Failed to encode WAL record for CRC calculation");
      goto error;
   }

   /* CRC over payload (everything after header) */
   if (pgmoneta_create_crc32c_buffer(encoded_record + SIZE_OF_XLOG_RECORD,
                                     record->header.xl_tot_len - SIZE_OF_XLOG_RECORD,
                                     &crc))
   {
      pgmoneta_log_error("Failed to calculate CRC for record data");
      goto error;
   }

   /* CRC over header bytes up to xl_crc (exclude xl_crc) */
   if (pgmoneta_create_crc32c_buffer(encoded_record,
                                     offsetof(struct xlog_record, xl_crc),
                                     &crc))
   {
      pgmoneta_log_error("Failed to calculate CRC for record header");
      goto error;
   }

   /* Finalize */
   if (pgmoneta_finalize_crc32c(&crc))
   {
      pgmoneta_log_error("Failed to finalize CRC32C calculation");
      goto error;
   }

   /* Save computed CRC into record header */
   record->header.xl_crc = crc;

   free(encoded_record);
   encoded_record = NULL;
   return 0;

error:
   if (encoded_record)
   {
      free(encoded_record);
      encoded_record = NULL;
   }
   return 1;
}

static char*
walfilter_wal_output_name(struct walfile* wf)
{
   size_t segno = 0;

   if (wf == NULL || wf->long_phd == NULL || wf->long_phd->xlp_seg_size == 0)
   {
      return NULL;
   }

   segno = (size_t)(wf->long_phd->std.xlp_pageaddr / wf->long_phd->xlp_seg_size);

   return pgmoneta_wal_file_name(wf->long_phd->std.xlp_tli, segno, wf->long_phd->xlp_seg_size);
}

/* First normal XID; 0-2 are invalid, bootstrap and frozen */
#define FIRST_NORMAL_XID 3

/* First normal object OID in PostgreSQL; OIDs below this are system catalogs.
 * Note: standalone WAL carries RelFileLocator.relNumber (filenode), not pg_class.oid,
 * so catalogs rewritten by VACUUM FULL / CLUSTER (relNumber >= FIRST_NORMAL_OBJECT_ID)
 * and TOAST table deletes cannot be distinguished from user tables without catalog state. */
#define FIRST_NORMAL_OBJECT_ID 16384

static bool
is_user_delete(struct decoded_xlog_record* rec)
{
   uint8_t info = 0;
   struct xl_heap_delete del;

   if (rec == NULL || rec->header.xl_rmid != RM_HEAP_ID || rec->main_data == NULL ||
       rec->main_data_len < sizeof(struct xl_heap_delete))
   {
      return false;
   }

   info = (rec->header.xl_info & ~XLR_INFO_MASK) & XLOG_HEAP_OPMASK;
   if (info != XLOG_HEAP_DELETE)
   {
      return false;
   }

   memcpy(&del, rec->main_data, sizeof(del));
   if ((del.flags & (XLH_DELETE_IS_PARTITION_MOVE | XLH_DELETE_IS_SUPER)) != 0)
   {
      return false;
   }

   if (XLogRecHasBlockRef(rec, 0) && rec->blocks[0].rlocator.relNumber < FIRST_NORMAL_OBJECT_ID)
   {
      return false;
   }

   return true;
}

/* A tracked block whose tuple offset doesn't matter, only the block */
#define WHOLE_BLOCK 0

static bool
xid_follows_or_equals(transaction_id a, transaction_id b)
{
   if (a < FIRST_NORMAL_XID || b < FIRST_NORMAL_XID)
   {
      return a >= b;
   }

   return (int32_t)(a - b) >= 0;
}

static int
add_filtered_tuple(struct filtered_tuples* tracked, struct decoded_bkp_block* blk,
                   offset_number offnum, transaction_id xmax, xlog_rec_ptr lsn)
{
   struct filtered_tuple* t = NULL;

   if (tracked->count == tracked->capacity)
   {
      int capacity = tracked->capacity == 0 ? 64 : tracked->capacity * 2;
      struct filtered_tuple* items = realloc(tracked->items, capacity * sizeof(struct filtered_tuple));

      if (items == NULL)
      {
         return 1;
      }

      tracked->items = items;
      tracked->capacity = capacity;
   }

   t = &tracked->items[tracked->count++];
   t->rlocator = blk->rlocator;
   t->forknum = blk->forknum;
   t->blkno = blk->blkno;
   t->offnum = offnum;
   t->xmax = xmax;
   t->lsn = lsn;

   return 0;
}

/**
 * Remember what a heap record that is about to be filtered out changed:
 * the tuple a DELETE or UPDATE made dead, and every heap block the record
 * touched. Must be called before the record is turned into a NOOP.
 *
 * @param tracked The tracked tuples
 * @param rec The record
 * @return 0 on success, otherwise 1
 */
static int
track_filtered_record(struct filtered_tuples* tracked, struct decoded_xlog_record* rec)
{
   uint8_t info = (rec->header.xl_info & ~XLR_INFO_MASK) & XLOG_HEAP_OPMASK;
   int dead_block = -1;
   offset_number dead_offnum = WHOLE_BLOCK;
   transaction_id dead_xmax = 0;

   if (rec->header.xl_rmid != RM_HEAP_ID && rec->header.xl_rmid != RM_HEAP2_ID)
   {
      return 0;
   }

   if (rec->header.xl_rmid == RM_HEAP_ID && rec->main_data != NULL)
   {
      if (info == XLOG_HEAP_DELETE && rec->main_data_len >= sizeof(struct xl_heap_delete))
      {
         struct xl_heap_delete del;

         memcpy(&del, rec->main_data, sizeof(del));
         dead_block = 0;
         dead_offnum = del.offnum;
         dead_xmax = del.xmax;
      }
      else if ((info == XLOG_HEAP_UPDATE || info == XLOG_HEAP_HOT_UPDATE) &&
               rec->main_data_len >= offsetof(struct xl_heap_update, new_xmax))
      {
         struct xl_heap_update upd;

         memset(&upd, 0, sizeof(upd));
         memcpy(&upd, rec->main_data, MIN(rec->main_data_len, sizeof(upd)));
         /* Like heap_xlog_update(): the old tuple is in block 1 if there is one */
         dead_block = XLogRecHasBlockRef(rec, 1) ? 1 : 0;
         dead_offnum = upd.old_offnum;
         dead_xmax = upd.old_xmax;
      }
   }

   for (int i = 0; i <= rec->max_block_id; i++)
   {
      if (!XLogRecHasBlockRef(rec, i))
      {
         continue;
      }

      if (add_filtered_tuple(tracked, &rec->blocks[i],
                             i == dead_block ? dead_offnum : WHOLE_BLOCK,
                             i == dead_block ? dead_xmax : 0,
                             rec->lsn))
      {
         return 1;
      }
   }

   return 0;
}

static int
filtered_tuple_cmp(const void* a, const void* b)
{
   const struct filtered_tuple* x = a;
   const struct filtered_tuple* y = b;

#define CMP_FIELD(f)               \
   if (x->f != y->f)               \
   {                               \
      return x->f < y->f ? -1 : 1; \
   }
   CMP_FIELD(rlocator.spcOid);
   CMP_FIELD(rlocator.dbOid);
   CMP_FIELD(rlocator.relNumber);
   CMP_FIELD(forknum);
   CMP_FIELD(blkno);
   CMP_FIELD(offnum);
#undef CMP_FIELD
   return 0;
}

static bool
same_block(struct filtered_tuple* t, struct decoded_bkp_block* blk)
{
   return t->rlocator.spcOid == blk->rlocator.spcOid &&
          t->rlocator.dbOid == blk->rlocator.dbOid &&
          t->rlocator.relNumber == blk->rlocator.relNumber &&
          t->forknum == blk->forknum &&
          t->blkno == blk->blkno;
}

/**
 * Find the first tracked tuple on a block (tracked must be sorted)
 */
static int
find_block(struct filtered_tuples* tracked, struct decoded_bkp_block* blk)
{
   struct filtered_tuple key;
   int lo = 0;
   int hi = tracked->count;

   memset(&key, 0, sizeof(key));
   key.rlocator = blk->rlocator;
   key.forknum = blk->forknum;
   key.blkno = blk->blkno;
   key.offnum = 0;

   while (lo < hi)
   {
      int mid = lo + (hi - lo) / 2;

      if (filtered_tuple_cmp(&tracked->items[mid], &key) < 0)
      {
         lo = mid + 1;
      }
      else
      {
         hi = mid;
      }
   }

   if (lo < tracked->count && same_block(&tracked->items[lo], blk))
   {
      return lo;
   }

   return -1;
}

static void
report_conflict(struct filtered_tuple* t, struct decoded_xlog_record* rec, char* what)
{
   pgmoneta_log_error("Cannot filter the record at %X/%X: the record at %X/%X (%s) changes "
                      "the same data in relation %u/%u/%u block %u%s",
                      LSN_FORMAT_ARGS(t->lsn), LSN_FORMAT_ARGS(rec->lsn), what,
                      t->rlocator.spcOid, t->rlocator.dbOid, t->rlocator.relNumber, t->blkno,
                      t->offnum != WHOLE_BLOCK ? "" : " (whole block)");
}

/**
 * Is offset offnum on block blk a tuple that a filtered record before lsn made dead?
 */
static struct filtered_tuple*
find_dead_tuple(struct filtered_tuples* tracked, struct decoded_bkp_block* blk,
                offset_number offnum, xlog_rec_ptr lsn)
{
   int i = find_block(tracked, blk);

   if (i < 0)
   {
      return NULL;
   }

   for (; i < tracked->count && same_block(&tracked->items[i], blk); i++)
   {
      if (tracked->items[i].offnum == offnum && tracked->items[i].lsn < lsn)
      {
         return &tracked->items[i];
      }
   }

   return NULL;
}

/**
 * Check the offsets a Heap2 PRUNE or VACUUM record removes against the
 * tuples made dead by filtered records
 */
static struct filtered_tuple*
prune_conflict(struct filtered_tuples* tracked, struct decoded_xlog_record* rec, uint32_t magic)
{
   uint8_t info = (rec->header.xl_info & ~XLR_INFO_MASK) & XLOG_HEAP_OPMASK;
   struct decoded_bkp_block* blk = NULL;
   offset_number* redirected = NULL;
   offset_number* nowdead = NULL;
   offset_number* nowunused = NULL;
   int nredirected = 0;
   int ndead = 0;
   int nunused = 0;
   struct filtered_tuple* t = NULL;

   if (rec->main_data == NULL || !XLogRecHasBlockData(rec, 0))
   {
      return NULL;
   }

   blk = &rec->blocks[0];

   if (magic >= WAL_MAGIC_V17)
   {
      uint16_t flags;
      int nplans;
      struct xlhp_freeze_plan* plans;
      offset_number* frz_offsets;

      if (info != XLOG_HEAP2_PRUNE_ON_ACCESS && info != XLOG_HEAP2_PRUNE_VACUUM_SCAN &&
          info != XLOG_HEAP2_PRUNE_VACUUM_CLEANUP)
      {
         return NULL;
      }

      if (magic >= WAL_MAGIC_V19)
      {
         flags = ((struct xl_heap_prune_v19*)rec->main_data)->flags;
      }
      else
      {
         flags = ((struct xl_heap_prune_v17*)rec->main_data)->flags;
      }

      heap_xlog_deserialize_prune_and_freeze(blk->data, flags, &nplans, &plans, &frz_offsets,
                                             &nredirected, &redirected, &ndead, &nowdead,
                                             &nunused, &nowunused);
   }
   else if (info == XLOG_HEAP2_PRUNE)
   {
      struct xl_heap_prune_v16* xlrec = (struct xl_heap_prune_v16*)rec->main_data;

      nredirected = xlrec->nredirected;
      ndead = xlrec->ndead;
      redirected = (offset_number*)blk->data;
      nowdead = redirected + (nredirected * 2);
      nowunused = nowdead + ndead;
      nunused = (int)(blk->data_len / sizeof(offset_number)) - (nredirected * 2) - ndead;
   }
   else if (info == XLOG_HEAP2_VACUUM)
   {
      nunused = ((struct xl_heap_vacuum*)rec->main_data)->nunused;
      nowunused = (offset_number*)blk->data;
   }
   else
   {
      return NULL;
   }

   /* For a redirect, the first offset of each pair is the one whose tuple goes away */
   for (int i = 0; i < nredirected && t == NULL; i++)
   {
      t = find_dead_tuple(tracked, blk, redirected[i * 2], rec->lsn);
   }
   for (int i = 0; i < ndead && t == NULL; i++)
   {
      t = find_dead_tuple(tracked, blk, nowdead[i], rec->lsn);
   }
   for (int i = 0; i < nunused && t == NULL; i++)
   {
      t = find_dead_tuple(tracked, blk, nowunused[i], rec->lsn);
   }

   return t;
}

/**
 * Fail if a record that is kept would undo the effect of filtering:
 * - a Heap2 PRUNE or VACUUM record that removes a tuple a filtered record
 *   made dead,
 * - a full-page image of a heap block a filtered record changed (the image
 *   can carry the filtered change and hint bits that make it visible), or
 * - a B-tree DELETE whose conflict horizon is at or after an XID that made
 *   a tracked tuple dead, in the same database (heap_index_delete_tuples()
 *   advances the horizon from the deleting XID of each removed entry's tuple).
 *
 * @param tracked The tuples changed by filtered records
 * @param file_count The number of WAL files
 * @param walfiles The WAL files
 * @return 0 if there is no conflict, otherwise 1
 */
static int
check_filter_conflicts(struct filtered_tuples* tracked, int file_count, struct walfile** walfiles)
{
   int conflicts = 0;

   if (tracked->count == 0)
   {
      return 0;
   }

   qsort(tracked->items, tracked->count, sizeof(struct filtered_tuple), filtered_tuple_cmp);

   for (int i = 0; i < file_count; i++)
   {
      struct walfile* wf = walfiles[i];
      struct deque_iterator* iter = NULL;

      if (wf == NULL || wf->records == NULL)
      {
         continue;
      }

      if (pgmoneta_deque_iterator_create(wf->records, &iter))
      {
         return 1;
      }

      while (pgmoneta_deque_iterator_next(iter))
      {
         struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
         uint8_t info = rec->header.xl_info & ~XLR_INFO_MASK;
         struct filtered_tuple* t = NULL;

         /* Filtered records are NOOPs now; NOOP redo applies none of their images */
         if (rec->header.xl_rmid == RM_XLOG_ID && info == XLOG_NOOP)
         {
            continue;
         }

         for (int b = 0; b <= rec->max_block_id && t == NULL; b++)
         {
            int j;

            if (!XLogRecHasBlockRef(rec, b) || !XLogRecHasBlockImage(rec, b) || !rec->blocks[b].apply_image)
            {
               continue;
            }

            j = find_block(tracked, &rec->blocks[b]);
            if (j >= 0 && tracked->items[j].lsn < rec->lsn)
            {
               t = &tracked->items[j];
               report_conflict(t, rec, "full-page image");
            }
         }

         if (t == NULL && rec->header.xl_rmid == RM_HEAP2_ID)
         {
            t = prune_conflict(tracked, rec, wf->long_phd != NULL ? wf->long_phd->std.xlp_magic : 0);
            if (t != NULL)
            {
               report_conflict(t, rec, "prune/vacuum");
            }
         }

         if (t == NULL && rec->header.xl_rmid == RM_BTREE_ID && info == XLOG_BTREE_DELETE &&
             rec->main_data != NULL && rec->main_data_len >= sizeof(transaction_id) &&
             XLogRecHasBlockRef(rec, 0))
         {
            transaction_id horizon;

            /* The first field of xl_btree_delete in every version */
            memcpy(&horizon, rec->main_data, sizeof(horizon));

            for (int k = 0; k < tracked->count && horizon >= FIRST_NORMAL_XID; k++)
            {
               struct filtered_tuple* c = &tracked->items[k];

               if (c->offnum != WHOLE_BLOCK && c->lsn < rec->lsn &&
                   c->rlocator.dbOid == rec->blocks[0].rlocator.dbOid &&
                   xid_follows_or_equals(horizon, c->xmax))
               {
                  t = c;
                  pgmoneta_log_error("Cannot filter the record at %X/%X: the B-tree DELETE at %X/%X in "
                                     "index %u/%u/%u has conflict horizon %u, at or after the filtered XID %u",
                                     LSN_FORMAT_ARGS(t->lsn), LSN_FORMAT_ARGS(rec->lsn),
                                     rec->blocks[0].rlocator.spcOid, rec->blocks[0].rlocator.dbOid,
                                     rec->blocks[0].rlocator.relNumber, horizon, t->xmax);
                  break;
               }
            }
         }

         if (t != NULL)
         {
            conflicts++;
         }
      }

      pgmoneta_deque_iterator_destroy(iter);
   }

   if (conflicts > 0)
   {
      pgmoneta_log_error("%d later record(s) would undo the filtering; no filtered WAL was written", conflicts);
      return 1;
   }

   return 0;
}

/**
 * Filter out DELETE operations from WAL files
 *
 * @param file_count Pointer to the number of WAL files
 * @param walfiles Pointer to the array of WAL file pointers
 * @param tracked The tuples changed by filtered records
 * @return 0 on success, non-zero on failure
 */
int
pgmoneta_filter_operation_delete(int* file_count, struct walfile*** walfiles, struct filtered_tuples* tracked)
{
#define XID_IS_DELETED(xid) \
   ({ int found = 0; \
           for (int k = 0; k < delete_xid_count; k++) { \
              if (delete_xids[k] == (xid)) { found = 1; break; } \
           } found; })

   transaction_id* delete_xids = NULL;
   int delete_xid_count = 0;
   int delete_xid_capacity = 16;
   int records_marked = 0;

   delete_xids = malloc(delete_xid_capacity * sizeof(transaction_id));
   if (!delete_xids)
   {
      return 1;
   }

   /* Pass 1: collect XIDs from DELETE records */
   for (int i = 0; i < *file_count; i++)
   {
      struct walfile* wf = (*walfiles)[i];
      if (wf == NULL || wf->records == NULL)
      {
         continue;
      }

      struct deque_iterator* iter = NULL;
      pgmoneta_deque_iterator_create(wf->records, &iter);

      while (pgmoneta_deque_iterator_next(iter))
      {
         struct decoded_xlog_record* rec = (struct decoded_xlog_record*)iter->value->data;
         if (is_user_delete(rec))
         {
            struct xl_heap_delete del;

            memcpy(&del, rec->main_data, sizeof(del));

            int already_exists = 0;
            for (int j = 0; j < delete_xid_count; j++)
            {
               if (delete_xids[j] == del.xmax)
               {
                  already_exists = 1;
                  break;
               }
            }

            if (already_exists)
            {
               continue;
            }

            if (delete_xid_count == delete_xid_capacity)
            {
               delete_xid_capacity *= 2;
               transaction_id* new_delete_xids = realloc(delete_xids, delete_xid_capacity * sizeof(transaction_id));
               if (!new_delete_xids)
               {
                  pgmoneta_deque_iterator_destroy(iter);
                  free(delete_xids);
                  return 1;
               }
               delete_xids = new_delete_xids;
            }

            delete_xids[delete_xid_count++] = del.xmax;
         }
      }
      pgmoneta_deque_iterator_destroy(iter);
   }

   /* Pass 2: mark matching records as NOOP */
   for (int i = 0; i < *file_count; i++)
   {
      struct walfile* wf = (*walfiles)[i];
      if (wf == NULL || wf->records == NULL)
      {
         continue;
      }

      struct deque_iterator* rec_iter = NULL;
      pgmoneta_deque_iterator_create(wf->records, &rec_iter);

      while (pgmoneta_deque_iterator_next(rec_iter))
      {
         struct decoded_xlog_record* rec = (struct decoded_xlog_record*)rec_iter->value->data;
         int match = 0;

         if (is_user_delete(rec))
         {
            match = 1;
         }

         if (!match)
         {
            if (XID_IS_DELETED(rec->header.xl_xid) || XID_IS_DELETED(rec->toplevel_xid))
            {
               match = 1;
            }
         }

         if (match)
         {
            if (track_filtered_record(tracked, rec))
            {
               pgmoneta_deque_iterator_destroy(rec_iter);
               free(delete_xids);
               return 1;
            }

            /* Change to NOOP (RM_XLOG, XLOG_NOOP) */
            rec->header.xl_info = XLOG_NOOP;
            rec->header.xl_rmid = RM_XLOG_ID;

            records_marked++;
         }
      }
      pgmoneta_deque_iterator_destroy(rec_iter);
   }

   pgmoneta_log_debug("Total records marked as NOOP: %d", records_marked);
   pgmoneta_log_debug("Total XIDs collected from DELETE: %d", delete_xid_count);
   if (delete_xid_count > 0)
   {
      char* delete_xids_str = NULL;
      for (int i = 0; i < delete_xid_count; i++)
      {
         delete_xids_str = pgmoneta_format_and_append(delete_xids_str, "%u%s", delete_xids[i], (i < delete_xid_count - 1) ? ", " : "");
      }
      pgmoneta_log_debug("Collected XIDs: %s", delete_xids_str ? delete_xids_str : "");
      free(delete_xids_str);
   }

   free(delete_xids);

   return 0;
}

/**
 * Filter out records with specific XIDs from WAL files
 *
 * @param file_count Pointer to the number of WAL files
 * @param walfiles Pointer to the array of WAL file pointers
 * @param xids Array of XIDs to filter out
 * @param xid_count Number of XIDs in the array
 * @param tracked The tuples changed by filtered records
 * @return 0 on success, non-zero on failure
 */
int
pgmoneta_filter_xids(int* file_count, struct walfile*** walfiles, uint32_t* xids, int xid_count, struct filtered_tuples* tracked)
{
#define XID_IS_FILTERED(xid) \
   ({ int found = 0; \
           for (int k = 0; k < xid_count; k++) { \
              if ((transaction_id) xids[k] == (xid)) { found = 1; break; } \
           } found; })

   int match = 0;
   struct deque_iterator* rec_iter = NULL;
   struct decoded_xlog_record* rec = NULL;

   if (xids == NULL || xid_count <= 0)
   {
      goto done;
   }

   /* Mark matching records as NOOP */
   for (int i = 0; i < *file_count; i++)
   {
      struct walfile* wf = (*walfiles)[i];
      if (wf == NULL || wf->records == NULL)
      {
         continue;
      }

      rec_iter = NULL;
      if (pgmoneta_deque_iterator_create(wf->records, &rec_iter))
      {
         pgmoneta_log_error("Failed to create iterator for WAL file records");
         goto error;
      }

      while (pgmoneta_deque_iterator_next(rec_iter))
      {
         rec = (struct decoded_xlog_record*)rec_iter->value->data;
         match = 0;

         /* Check if the record's XID or toplevel_xid matches any of the filtered XIDs */
         if (XID_IS_FILTERED(rec->header.xl_xid) ||
             (rec->toplevel_xid != INVALID_TRANSACTION_ID && XID_IS_FILTERED(rec->toplevel_xid)))
         {
            match = 1;
         }

         if (match)
         {
            if (track_filtered_record(tracked, rec))
            {
               goto error;
            }

            /* Change to NOOP (RM_XLOG, XLOG_NOOP) */
            rec->header.xl_info = XLOG_NOOP;
            rec->header.xl_rmid = RM_XLOG_ID;
         }
      }
      pgmoneta_deque_iterator_destroy(rec_iter);
   }

   if (xid_count > 0)
   {
      char* filter_xids_str = NULL;
      for (int i = 0; i < xid_count; i++)
      {
         filter_xids_str = pgmoneta_format_and_append(filter_xids_str, "%u%s", xids[i], (i < xid_count - 1) ? ", " : "");
      }
      pgmoneta_log_debug("Filtered XIDs: %s", filter_xids_str ? filter_xids_str : "");
      free(filter_xids_str);
   }

done:
   return 0;

error:
   if (rec_iter)
   {
      pgmoneta_deque_iterator_destroy(rec_iter);
      rec_iter = NULL;
   }

   return 1;
}

int
main(int argc, char* argv[])
{
   config_t yaml_config;
   struct walfilter_configuration* config = NULL;
   char* logfile = NULL;
   int walfiles_capacity = 0;
   struct deque_iterator* file_iter = NULL;
   struct deque* files = NULL;
   char* file_path = NULL;
   char* wal_files_path = NULL;
   int loaded = 1;
   char* configuration_path = NULL;
   size_t size;
   char* tmp_wal = NULL;
   struct walfile* wf = NULL;
   char* wal_path = NULL;
   struct walfile** walfiles = NULL;
   int walfile_count = 0;
   struct filtered_tuples tracked = {0};
   char* target_pg_wal_dir = NULL;
   char secure_temp_dir[MAX_PATH];
   int secure_temp_dir_created = 0;
   int optind = 0;
   char* yaml_file = NULL;
   int num_results = 0;
   int num_options = 0;
   int ret = 0;

   cli_option options[] = {
      {"c", "config", true},
      {"V", "version", false},
      {"?", "help", false},
   };

   num_options = sizeof(options) / sizeof(options[0]);
   cli_result results[num_options];

   if (argc < 2)
   {
      usage();
      return 0;
   }

   num_results = cmd_parse(argc, argv, options, num_options, results, num_options, true, &yaml_file, &optind);

   if (num_results < 0)
   {
      pgmoneta_log_error("Error parsing command line\n");
      return 1;
   }

   for (int i = 0; i < num_results; i++)
   {
      char* optname = results[i].option_name;
      char* optarg = results[i].argument;

      if (optname == NULL)
      {
         break;
      }
      else if (pgmoneta_compare_string(optname, "c") || pgmoneta_compare_string(optname, "config"))
      {
         configuration_path = optarg;
      }
      else if (pgmoneta_compare_string(optname, "V") || pgmoneta_compare_string(optname, "version"))
      {
         version();
         exit(0);
      }
      else if (pgmoneta_compare_string(optname, "?") || pgmoneta_compare_string(optname, "help"))
      {
         usage();
         exit(0);
      }
   }

   if (yaml_file == NULL)
   {
      warnx("Missing <yaml_config_file> argument");
      usage();
      return 1;
   }

   size = sizeof(struct walfilter_configuration);
   if (pgmoneta_create_shared_memory(size, HUGEPAGE_OFF, &shmem))
   {
      pgmoneta_log_fatal("Error creating shared memory");
      goto error;
   }

   if (pgmoneta_parse_yaml_config(yaml_file, &yaml_config))
   {
      pgmoneta_log_fatal("Failed to parse configuration\n");
      goto error;
   }

   if (yaml_config.source_dir == NULL || yaml_config.target_dir == NULL)
   {
      pgmoneta_log_error("Source and target directories must be specified in the configuration");
      goto error;
   }

   pgmoneta_init_walfilter_configuration(shmem);
   config = (struct walfilter_configuration*)shmem;

   /* Override configuration_path if provided via CLI, otherwise use from YAML */
   if (configuration_path == NULL)
   {
      configuration_path = yaml_config.configuration_file;
   }

   if (configuration_path != NULL)
   {
      if (!pgmoneta_exists(configuration_path))
      {
         errx(1, "Configuration file not found: %s", configuration_path);
      }

      if (!pgmoneta_is_file(configuration_path))
      {
         errx(1, "Configuration path is not a file: %s", configuration_path);
      }

      if (access(configuration_path, R_OK) != 0)
      {
         errx(1, "Can't read configuration file: %s\n"
                 "Permission denied. Try: chmod +r %s",
              configuration_path, configuration_path);
      }

      int cfg_ret = pgmoneta_validate_config_file(configuration_path);
      if (cfg_ret == EINVAL)
      {
         errx(1, "Configuration file contains binary data or is invalid: %s\n"
                 "Configuration must be a text file",
              configuration_path);
      }
      else if (cfg_ret == ENOENT)
      {
         errx(1, "Configuration file error: %s\n"
                 "File not found or not accessible",
              configuration_path);
      }
      else if (cfg_ret == EACCES)
      {
         errx(1, "Cannot read configuration file: %s\n"
                 "Permission denied",
              configuration_path);
      }
      else if (cfg_ret != 0)
      {
         errx(1, "Configuration file validation failed: %s (error code: %d)",
              configuration_path, cfg_ret);
      }

      loaded = pgmoneta_read_walfilter_configuration(shmem, configuration_path);

      if (loaded == ENOENT)
      {
         errx(1, "Configuration file not found: %s\n"
                 "Please ensure the file exists and is readable",
              configuration_path);
      }
      else if (loaded == EINVAL)
      {
         errx(1, "Configuration syntax error in: %s\n"
                 "\n"
                 "Valid [pgmoneta-walfilter] section options:\n"
                 "  - log_type = console|file (default: console)\n"
                 "  - log_level = (debug5|debug4|debug3|debug2|debug1|info|warn|error|fatal) (default: info)\n"
                 "  - log_path = /path/to/logfile (optional if log_type = console)\n"
                 "\n"
                 "Valid server sections [server_name]:\n"
                 "  - host = hostname (required)\n"
                 "  - port = port_number (required)\n"
                 "  - user = username (required)\n"
                 "\n"
                 "Example configuration:\n"
                 "  [pgmoneta-walfilter]\n"
                 "  log_type = console\n"
                 "  log_level = info\n"
                 "\n"
                 "  [primary]\n"
                 "  host = localhost\n"
                 "  port = 5432\n"
                 "  user = replication_user",
              configuration_path);
      }
      else if (loaded != 0)
      {
         errx(1, "Failed to read configuration: %s (error code: %d)",
              configuration_path, loaded);
      }
   }
   else
   {
      config->common.log_level = PGMONETA_LOGGING_LEVEL_WARN;
   }

   if (loaded && pgmoneta_exists(PGMONETA_WALFILTER_DEFAULT_CONFIG_FILE_PATH))
   {
      loaded = pgmoneta_read_walfilter_configuration(shmem, PGMONETA_WALFILTER_DEFAULT_CONFIG_FILE_PATH);
   }

   if (loaded)
   {
      config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   }
   else
   {
      if (logfile)
      {
         config->common.log_type = PGMONETA_LOGGING_TYPE_FILE;
         memset(&config->common.log_path[0], 0, MISC_LENGTH);
         memcpy(&config->common.log_path[0], logfile, MIN((size_t)(MISC_LENGTH - 1), strlen(logfile)));
      }
   }

   if (pgmoneta_validate_walfilter_configuration())
   {
      goto error;
   }

   if (pgmoneta_start_logging())
   {
      goto error;
   }

   /* Use source_dir directly as the WAL files directory */
   wal_files_path = pgmoneta_append(wal_files_path, yaml_config.source_dir);

   pgmoneta_log_debug("WAL files path: %s", wal_files_path);

   /* Get WAL files and TAR archives using unified API */
   if (pgmoneta_get_files(PGMONETA_FILE_TYPE_WAL | PGMONETA_FILE_TYPE_TAR, wal_files_path, true, &files))
   {
      pgmoneta_log_error("Failed to get files from %s\n", wal_files_path);
      goto error;
   }

   partial_record = malloc(sizeof(struct partial_xlog_record));
   if (partial_record == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for partial_record");
      goto error;
   }

   partial_record->data_buffer_bytes_read = 0;
   partial_record->xlog_record_bytes_read = 0;
   partial_record->xlog_record = NULL;
   partial_record->data_buffer = NULL;

   walfiles_capacity = pgmoneta_deque_size(files);
   if (walfiles_capacity <= 0)
   {
      walfiles_capacity = 1;
   }

   walfiles = malloc(walfiles_capacity * sizeof(struct walfile*));
   if (walfiles == NULL)
   {
      pgmoneta_log_error("Failed to allocate memory for walfiles array");
      goto error;
   }

   for (int i = 0; i < walfiles_capacity; i++)
   {
      walfiles[i] = NULL;
   }

   pgmoneta_deque_iterator_create(files, &file_iter);
   while (pgmoneta_deque_iterator_next(file_iter))
   {
      char* current_file = (char*)file_iter->value->data;
      uint32_t file_type = pgmoneta_extraction_get_file_type(current_file);

      /* Handle TAR files - extract and process WAL files inside */
      if (file_type & PGMONETA_FILE_TYPE_TAR)
      {
         char tar_temp_template[MAX_PATH];
         char* tar_temp_dir = NULL;
         char* tar_archive_copy = NULL;
         char* current_file_copy = NULL;
         struct stat archive_stat;
         unsigned long free_space = 0;
         struct deque* tar_wal_files = NULL;
         struct deque_iterator* tar_iter = NULL;

         pgmoneta_snprintf(tar_temp_template, sizeof(tar_temp_template), "%s/pgmoneta_walfilter_XXXXXX", pgmoneta_get_tmpdir());
         tar_temp_dir = mkdtemp(tar_temp_template);
         if (tar_temp_dir == NULL)
         {
            pgmoneta_log_error("Failed to create temp directory for TAR extraction");
            continue;
         }

         current_file_copy = pgmoneta_append(current_file_copy, current_file);
         if (current_file_copy == NULL)
         {
            pgmoneta_log_error("Failed to allocate memory for TAR path copy");
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         tar_archive_copy = pgmoneta_append(tar_archive_copy, tar_temp_dir);
         tar_archive_copy = pgmoneta_append(tar_archive_copy, "/");
         tar_archive_copy = pgmoneta_append(tar_archive_copy, basename(current_file_copy));
         if (tar_archive_copy == NULL)
         {
            pgmoneta_log_error("Failed to build TAR staging path");
            free(current_file_copy);
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         memset(&archive_stat, 0, sizeof(struct stat));
         if (stat(current_file, &archive_stat))
         {
            pgmoneta_log_error("Failed to stat TAR archive: %s", current_file);
            free(tar_archive_copy);
            free(current_file_copy);
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         free_space = pgmoneta_free_space(tar_temp_dir);
         if (archive_stat.st_size > 0 && (free_space == 0 || (uint64_t)archive_stat.st_size > (uint64_t)free_space))
         {
            pgmoneta_log_error("Not enough temporary space to stage TAR archive: %s", current_file);
            free(tar_archive_copy);
            free(current_file_copy);
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         if (pgmoneta_copy_file(current_file, tar_archive_copy, NULL))
         {
            pgmoneta_log_error("Failed to stage TAR archive: %s", current_file);
            free(tar_archive_copy);
            free(current_file_copy);
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         if (pgmoneta_extract_file(tar_archive_copy, 0, false, NULL, &tar_temp_dir))
         {
            pgmoneta_log_error("Failed to extract TAR archive: %s", current_file);
            free(tar_archive_copy);
            free(current_file_copy);
            pgmoneta_delete_directory(tar_temp_dir);
            continue;
         }

         if (pgmoneta_get_files(PGMONETA_FILE_TYPE_WAL, tar_temp_dir, true, &tar_wal_files) == 0 && tar_wal_files != NULL)
         {
            pgmoneta_deque_iterator_create(tar_wal_files, &tar_iter);
            while (pgmoneta_deque_iterator_next(tar_iter))
            {
               char* tar_wal_path = (char*)tar_iter->value->data;

               if (pgmoneta_read_walfile(-1, tar_wal_path, &wf))
               {
                  pgmoneta_log_error("Failed to read WAL file from TAR: %s", tar_wal_path);
                  continue;
               }

               /* tar_iter walks tar_wal_files (fixed); this only grows the destination
                * walfiles array because one TAR can contribute many WAL entries. */
               if (walfile_count >= walfiles_capacity)
               {
                  walfiles_capacity *= 2;
                  struct walfile** new_walfiles = realloc(walfiles, walfiles_capacity * sizeof(struct walfile*));
                  if (new_walfiles == NULL)
                  {
                     pgmoneta_destroy_walfile(wf);
                     wf = NULL;
                     continue;
                  }
                  walfiles = new_walfiles;
               }

               walfiles[walfile_count] = wf;
               walfile_count++;
               wf = NULL;
            }
            pgmoneta_deque_iterator_destroy(tar_iter);
         }

         free(tar_archive_copy);
         free(current_file_copy);
         pgmoneta_deque_destroy(tar_wal_files);
         pgmoneta_delete_directory(tar_temp_dir);
         continue;
      }

      /* Regular WAL file handling */
      file_path = strdup(current_file);
      if (file_path == NULL)
      {
         goto error;
      }

      if (!pgmoneta_is_file(file_path))
      {
         pgmoneta_log_fatal("WAL file at %s does not exist", file_path);
         goto error;
      }

      free(wal_path);
      wal_path = NULL;
      wal_path = pgmoneta_append(wal_path, file_path);

      if (pgmoneta_is_encrypted(wal_path) || pgmoneta_is_compressed(wal_path))
      {
         if (!secure_temp_dir_created)
         {
            pgmoneta_snprintf(secure_temp_dir, sizeof(secure_temp_dir), "%s/pgmoneta-walfilter-XXXXXX", pgmoneta_get_tmpdir());
            if (mkdtemp(secure_temp_dir) == NULL)
            {
               pgmoneta_log_fatal("Failed to create secure temporary directory: %s", strerror(errno));
               goto error;
            }
            secure_temp_dir_created = 1;
         }

         free(tmp_wal);
         tmp_wal = NULL;
         tmp_wal = pgmoneta_format_and_append(tmp_wal, "%s/%s", secure_temp_dir, basename(wal_path));

         if (pgmoneta_extract_file(wal_path, 0, true, NULL, &tmp_wal))
         {
            pgmoneta_log_fatal("Failed to extract WAL file at %s", file_path);
            goto error;
         }

         free(wal_path);
         wal_path = NULL;
         wal_path = pgmoneta_append(wal_path, tmp_wal);
      }

      if (pgmoneta_read_walfile(-1, wal_path, &wf))
      {
         pgmoneta_log_fatal("Failed to read WAL file at %s", file_path);
         goto error;
      }

      walfiles[walfile_count] = wf;
      walfile_count++;
      wf = NULL;

      free(file_path);
      file_path = NULL;
   }
   pgmoneta_deque_iterator_destroy(file_iter);
   file_iter = NULL;

   if (yaml_config.operation_count > 0)
   {
      for (int i = 0; i < yaml_config.operation_count; i++)
      {
         if (pgmoneta_compare_string(yaml_config.operations[i], OPERATION_DELETE))
         {
            if (pgmoneta_filter_operation_delete(&walfile_count, &walfiles, &tracked))
            {
               pgmoneta_log_error("Failed to apply filter on operation %s", yaml_config.operations[i]);
               goto error;
            }
         }
         else
         {
            pgmoneta_log_error("Unknown operation in rules: %s", yaml_config.operations[i]);
            goto error;
         }
      }
   }

   if (yaml_config.xid_count > 0)
   {
      if (pgmoneta_filter_xids(&walfile_count, &walfiles, yaml_config.xids, yaml_config.xid_count, &tracked))
      {
         pgmoneta_log_error("Failed to apply filter on XIDs");
         goto error;
      }
   }

   if (check_filter_conflicts(&tracked, walfile_count, walfiles))
   {
      goto error;
   }

   pgmoneta_process_walfiles(walfile_count, walfiles);

   if (pgmoneta_exists(yaml_config.target_dir))
   {
      if (pgmoneta_delete_directory(yaml_config.target_dir))
      {
         pgmoneta_log_error("Failed to clear target data directory: %s", yaml_config.target_dir);
         goto error;
      }
   }

   if (pgmoneta_mkdir(yaml_config.target_dir))
   {
      pgmoneta_log_error("Failed to create target data directory: %s", yaml_config.target_dir);
      goto error;
   }

   target_pg_wal_dir = pgmoneta_append(target_pg_wal_dir, yaml_config.target_dir);

   if (chdir(target_pg_wal_dir))
   {
      pgmoneta_log_error("Failed to change directory to %s", target_pg_wal_dir);
      goto error;
   }

   for (int i = 0; i < walfile_count; i++)
   {
      char* output_file_name = NULL;

      if (walfiles[i] == NULL)
      {
         pgmoneta_log_error("WAL file %d is NULL", i);
         goto error;
      }

      output_file_name = walfilter_wal_output_name(walfiles[i]);
      if (output_file_name == NULL)
      {
         pgmoneta_log_error("Failed to derive output WAL file name for index %d", i);
         goto error;
      }

      if (pgmoneta_write_walfile(walfiles[i], -1, output_file_name))
      {
         pgmoneta_log_error("Failed to write WAL file %d (%s)", i, output_file_name);
         free(output_file_name);
         output_file_name = NULL;
         goto error;
      }

      pgmoneta_log_debug("WAL file %d written successfully: %s", i, output_file_name);
      free(output_file_name);
      output_file_name = NULL;
   }

   pgmoneta_log_info("Filtered WAL files written successfully to %s", target_pg_wal_dir);

   goto cleanup;

error:
   ret = 1;
   pgmoneta_log_error("An error occurred while processing WAL files. Please check the logs for details.");

cleanup:
   if (walfiles != NULL)
   {
      for (int i = 0; i < walfile_count; i++)
      {
         if (walfiles[i] != NULL)
         {
            pgmoneta_destroy_walfile(walfiles[i]);
            walfiles[i] = NULL;
         }
      }
      free(walfiles);
      walfiles = NULL;
   }

   free(tracked.items);
   free(target_pg_wal_dir);
   target_pg_wal_dir = NULL;
   free(tmp_wal);
   tmp_wal = NULL;
   free(wal_path);
   wal_path = NULL;
   if (partial_record != NULL)
   {
      if (partial_record->xlog_record != NULL)
      {
         free(partial_record->xlog_record);
         partial_record->xlog_record = NULL;
      }
      if (partial_record->data_buffer != NULL)
      {
         free(partial_record->data_buffer);
         partial_record->data_buffer = NULL;
      }
      free(partial_record);
      partial_record = NULL;
   }
   if (file_path != NULL)
   {
      free(file_path);
      file_path = NULL;
   }
   if (wal_files_path != NULL)
   {
      free(wal_files_path);
      wal_files_path = NULL;
   }

   pgmoneta_deque_destroy(files);
   if (file_iter != NULL)
   {
      pgmoneta_deque_iterator_destroy(file_iter);
   }

   cleanup_config(&yaml_config);

   if (secure_temp_dir_created)
   {
      pgmoneta_delete_directory(secure_temp_dir);
   }

   if (shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, size);
   }

   return ret;
}
