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
#include <walfile/rm_xact.h>
#include <walfile/rmgr.h>
#include <walfile/sinval.h>
#include <walfile/wal_reader.h>
#include <value.h>
#include <walfile.h>
#include <tswalutils.h>

/* system */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static struct decoded_xlog_record*
create_record(uint8_t rmid, uint8_t info, transaction_id xid,
              void* main_data_src, uint32_t main_data_len)
{
   struct decoded_xlog_record* rec = NULL;
   uint32_t total_length = 0;

   rec = (struct decoded_xlog_record*)malloc(sizeof(struct decoded_xlog_record));
   if (rec == NULL)
   {
      goto error;
   }

   memset(rec, 0, sizeof(struct decoded_xlog_record));

   rec->main_data_len = main_data_len;
   rec->max_block_id = RANDOM_MAX_BLOCK_ID;
   rec->oversized = RANDOM_OVERSIZED;
   rec->record_origin = RANDOM_RECORD_ORIGIN;
   rec->toplevel_xid = RANDOM_TOPLEVEL_XID;
   rec->partial = RANDOM_PARTIAL;

   total_length = sizeof(struct xlog_record);

   if (rec->main_data_len > 0)
   {
      total_length += sizeof(uint8_t);
      if (rec->main_data_len <= UINT8_MAX)
      {
         total_length += sizeof(uint8_t);
      }
      else
      {
         total_length += sizeof(uint32_t);
      }
      total_length += rec->main_data_len;
   }

   rec->header.xl_tot_len = total_length;
   rec->header.xl_xid = xid;
   rec->header.xl_prev = 0;
   rec->header.xl_info = info;
   rec->header.xl_rmid = rmid;
   rec->header.xl_crc = 0;
   rec->size = rec->header.xl_tot_len;

   for (int i = 0; i < XLR_MAX_BLOCK_ID + 1; i++)
   {
      rec->blocks[i].in_use = false;
      rec->blocks[i].bimg_len = 0;
      rec->blocks[i].data_len = 0;
      rec->blocks[i].bkp_image = NULL;
      rec->blocks[i].data = NULL;
   }

   if (main_data_len > 0 && main_data_src != NULL)
   {
      rec->main_data = (char*)malloc(main_data_len);
      if (rec->main_data == NULL)
      {
         goto error;
      }
      memcpy(rec->main_data, main_data_src, main_data_len);
   }

   return rec;

error:
   if (rec != NULL)
   {
      free(rec->main_data);
      free(rec);
   }

   return NULL;
}

static struct walfile*
create_walfile_shell(void)
{
   struct walfile* wf = NULL;

   wf = (struct walfile*)malloc(sizeof(struct walfile));
   if (wf == NULL)
   {
      goto error;
   }

   memset(wf, 0, sizeof(struct walfile));

   wf->long_phd = (struct xlog_long_page_header_data*)malloc(sizeof(struct xlog_long_page_header_data));
   if (wf->long_phd == NULL)
   {
      goto error;
   }

   memset(wf->long_phd, 0, sizeof(struct xlog_long_page_header_data));
   wf->long_phd->std.xlp_pageaddr = RANDOM_PAGEADDR;
   wf->long_phd->std.xlp_magic = WAL_MAGIC_V14;
   wf->long_phd->std.xlp_info = RANDOM_INFO;
   wf->long_phd->std.xlp_tli = RANDOM_TLI;
   wf->long_phd->xlp_seg_size = RANDOM_SEG_SIZE;
   wf->long_phd->xlp_xlog_blcksz = RANDOM_XLOG_BLCKSZ;
   wf->long_phd->std.xlp_rem_len = RANDOM_REMLEN;

   if (pgmoneta_deque_create(false, &wf->page_headers))
   {
      goto error;
   }

   if (pgmoneta_deque_create(false, &wf->records))
   {
      goto error;
   }

   return wf;

error:
   if (wf != NULL)
   {
      pgmoneta_deque_destroy(wf->records);
      pgmoneta_deque_destroy(wf->page_headers);
      free(wf->long_phd);
      free(wf);
   }

   return NULL;
}

/* Appends one array at a MAXALIGN'ed cursor, the way PostgreSQL lays out a PREPARE record */
static uint32_t
append_prepare_array(char* payload, uint32_t offset, const void* src, size_t len)
{
   memcpy(payload + offset, src, len);

   return offset + (uint32_t)MAXALIGN(len);
}

struct walfile*
pgmoneta_test_generate_prepare_wal_v14(enum prepare_shape shape)
{
   struct walfile* wf = NULL;
   struct decoded_xlog_record* rec = NULL;
   struct xl_xact_prepare_v14 hdr;
   struct rel_file_node commit_rels[PREPARE_COMMIT_RELS] = {
      {PREPARE_SPC, PREPARE_DB, 16384},
      {PREPARE_SPC, PREPARE_DB, 16385}};
   struct rel_file_node abort_rels[PREPARE_ABORT_RELS] = {
      {PREPARE_SPC, PREPARE_DB, 16386},
      {PREPARE_SPC, PREPARE_DB, 16387}};
   transaction_id subxacts[PREPARE_SUBXACTS] = {PREPARE_SUBXACT_FIRST, PREPARE_SUBXACT_SECOND};
   union shared_invalidation_message msgs[PREPARE_INVALMSGS];
   uint16_t gidlen = (uint16_t)strlen(PREPARE_GID) + 1;
   char payload[512];
   uint32_t len = 0;

   /* PostgreSQL 14 has no dropped-stats arrays, and its pg_waldump prints no origin for a PREPARE */
   if (shape == PREPARE_SHAPE_DROPPED_STATS || shape == PREPARE_SHAPE_ORIGIN)
   {
      return NULL;
   }

   memset(msgs, 0, sizeof(msgs));
   msgs[0].cc.id = PREPARE_INVAL_FIRST;
   msgs[0].cc.db_id = PREPARE_DB;
   msgs[1].cc.id = PREPARE_INVAL_SECOND;
   msgs[1].cc.db_id = PREPARE_DB;

   memset(&hdr, 0, sizeof(hdr));
   hdr.xid = PREPARE_XID;
   hdr.database = PREPARE_DB;
   hdr.prepared_at = RANDOM_TIME;
   hdr.nsubxacts = PREPARE_SUBXACTS;
   hdr.ncommitrels = PREPARE_COMMIT_RELS;
   hdr.nabortrels = PREPARE_ABORT_RELS;
   hdr.ninvalmsgs = PREPARE_INVALMSGS;
   hdr.gidlen = gidlen;

   if (shape == PREPARE_SHAPE_INITFILEINVAL)
   {
      hdr.initfileinval = true;
   }
   else if (shape == PREPARE_SHAPE_COUNT_PAST_END)
   {
      hdr.ninvalmsgs = PREPARE_BAD_INVALMSGS;
   }
   else if (shape == PREPARE_SHAPE_NEGATIVE_COUNT)
   {
      hdr.nsubxacts = -1;
      hdr.ninvalmsgs = -1;
   }

   memset(payload, 0, sizeof(payload));

   len = append_prepare_array(payload, len, &hdr, sizeof(hdr));
   len = append_prepare_array(payload, len, PREPARE_GID, gidlen);
   len = append_prepare_array(payload, len, subxacts, sizeof(subxacts));
   len = append_prepare_array(payload, len, commit_rels, sizeof(commit_rels));
   len = append_prepare_array(payload, len, abort_rels, sizeof(abort_rels));
   len = append_prepare_array(payload, len, msgs, sizeof(msgs));

   /* A GID that claims the whole record leaves no room for itself */
   if (shape == PREPARE_SHAPE_GID_PAST_END)
   {
      hdr.gidlen = (uint16_t)len;
   }

   hdr.total_len = len;
   memcpy(payload, &hdr, sizeof(hdr));

   if (shape == PREPARE_SHAPE_SHORT_RECORD)
   {
      len = PREPARE_SHORT_DATALEN;
   }
   else if (shape == PREPARE_SHAPE_GID_PADDING_PAST_END)
   {
      len = (uint32_t)MAXALIGN(sizeof(struct xl_xact_prepare_v14)) + gidlen;
   }

   wf = create_walfile_shell();
   if (wf == NULL)
   {
      return NULL;
   }

   rec = create_record(RM_XACT_ID, XLOG_XACT_PREPARE, PREPARE_XID, payload, len);
   if (rec == NULL || pgmoneta_deque_add(wf->records, NULL, (uintptr_t)rec, ValueRef))
   {
      if (rec != NULL)
      {
         free(rec->main_data);
         free(rec);
      }
      pgmoneta_destroy_walfile(wf);
      return NULL;
   }

   return wf;
}
