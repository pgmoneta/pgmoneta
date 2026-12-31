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

#include <wal.h>
#include <walfile/rm_standby.h>
#include <walfile/wal_reader.h>
#include <utils.h>

/* system */
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

struct xl_running_xacts*
create_xl_running_xacts(void)
{
   struct xl_running_xacts* wrapper = malloc(sizeof(struct xl_running_xacts));

   wrapper->parse = xl_running_xacts_parse_v18;
   wrapper->format = xl_running_xacts_format_v18;

   return wrapper;
}

void
xl_running_xacts_parse_v18(struct xl_running_xacts* wrapper, void* rec)
{
   struct xl_running_xacts_v18* xlrec_v18 = &wrapper->data;

   /* Parse PostgreSQL 18 structure without dbid field */
   memcpy(xlrec_v18, rec, sizeof(struct xl_running_xacts_v18));
}

char*
xl_running_xacts_format_v18(struct xl_running_xacts* wrapper, char* buf)
{
   struct xl_running_xacts_v18* xlrec_v18 = &wrapper->data;

   buf = pgmoneta_format_and_append(buf, "next_xid %u latest_completed_xid %u oldest_running_xid %u",
                                    xlrec_v18->next_xid,
                                    xlrec_v18->latest_completed_xid,
                                    xlrec_v18->oldest_running_xid);
   return buf;
}

char*
pgmoneta_wal_standby_desc_invalidations(char* buf, int nmsgs, union shared_invalidation_message* msgs, oid dbId, oid tsId, bool rel_cache_init_file_inval)
{
   int i;

   /* Do nothing if there are no invalidation messages */
   if (nmsgs <= 0)
   {
      return buf;
   }

   if (rel_cache_init_file_inval)
   {
      buf = pgmoneta_format_and_append(buf, "; relcache init file inval db_id %u ts_id %u", dbId, tsId);
   }

   buf = pgmoneta_format_and_append(buf, "; inval msgs:");
   for (i = 0; i < nmsgs; i++)
   {
      union shared_invalidation_message* msg = &msgs[i];

      if (msg->id >= 0)
      {
         buf = pgmoneta_format_and_append(buf, " catcache %d", msg->id);
      }
      else if (msg->id == SHAREDINVALCATALOG_ID)
      {
         buf = pgmoneta_format_and_append(buf, " catalog %u", msg->cat.cat_id);
      }
      else if (msg->id == SHAREDINVALRELCACHE_ID)
      {
         buf = pgmoneta_format_and_append(buf, " relcache %u", msg->rc.rel_id);
      }
      /* not expected, but print something anyway */
      else if (msg->id == SHAREDINVALSMGR_ID)
      {
         buf = pgmoneta_format_and_append(buf, " smgr");
      }
      /* not expected, but print something anyway */
      else if (msg->id == SHAREDINVALRELMAP_ID)
      {
         char* dbname = NULL;

         if (pgmoneta_get_database_name(msg->rm.db_id, &dbname))
         {
            free(dbname);
            return NULL;
         }
         buf = pgmoneta_format_and_append(buf, " relmap db %s", dbname);

         free(dbname);
      }
      else if (msg->id == SHAREDINVALSNAPSHOT_ID)
      {
         buf = pgmoneta_format_and_append(buf, " snapshot %u", msg->sn.rel_id);
      }
      else
      {
         buf = pgmoneta_format_and_append(buf, " unrecognized id %d", msg->id);
      }
   }
   return buf;
}

char*
pgmoneta_wal_standby_desc(char* buf, struct decoded_xlog_record* record)
{
   char* rec = record->main_data;
   uint32_t len = record->main_data_len;
   uint8_t info = record->header.xl_info & ~XLR_INFO_MASK;
   char* dbname = NULL;
   char* relname = NULL;

   if (info == XLOG_STANDBY_LOCK)
   {
      struct xl_standby_locks* xlrec = (struct xl_standby_locks*)rec;
      size_t header = offsetof(struct xl_standby_locks, locks);
      int i;

      /* nlocks comes from the WAL: every lock must be inside the main data */
      if (rec == NULL || len < header)
      {
         return buf;
      }
      if (xlrec->nlocks < 0 || (size_t)xlrec->nlocks > (len - header) / sizeof(struct xl_standby_lock))
      {
         return pgmoneta_format_and_append(buf, "invalid number of locks: %d", xlrec->nlocks);
      }

      for (i = 0; i < xlrec->nlocks; i++)
      {
         if (pgmoneta_get_database_name(xlrec->locks[i].db_oid, &dbname))
         {
            goto error;
         }

         if (pgmoneta_get_relation_name(xlrec->locks[i].rel_oid, &relname))
         {
            goto error;
         }

         buf = pgmoneta_format_and_append(buf, "xid %u db %s rel %s ",
                                          xlrec->locks[i].xid, dbname,
                                          relname);

         free(dbname);
         dbname = NULL;
         free(relname);
         relname = NULL;
      }
   }
   else if (info == XLOG_RUNNING_XACTS)
   {
      struct xl_running_xacts* wrapper = NULL;

      if (rec == NULL || len < sizeof(struct xl_running_xacts_v18))
      {
         return buf;
      }
      wrapper = create_xl_running_xacts();

      /* Parse the record based on version */
      wrapper->parse(wrapper, rec);

      /* Format the record */
      buf = wrapper->format(wrapper, buf);

      free(wrapper);
   }
   else if (info == XLOG_INVALIDATIONS)
   {
      struct xl_invalidations* xlrec = (struct xl_invalidations*)rec;
      size_t header = offsetof(struct xl_invalidations, msgs);

      /* nmsgs comes from the WAL: every message must be inside the main data */
      if (rec == NULL || len < header)
      {
         return buf;
      }
      if (xlrec->nmsgs < 0 || (size_t)xlrec->nmsgs > (len - header) / sizeof(union shared_invalidation_message))
      {
         return pgmoneta_format_and_append(buf, "; invalid number of invalidation messages: %d", xlrec->nmsgs);
      }
      buf = pgmoneta_wal_standby_desc_invalidations(buf, xlrec->nmsgs, xlrec->msgs,
                                                    xlrec->dbId, xlrec->tsId,
                                                    xlrec->relcacheInitFileInval);
   }

   return buf;

error:
   free(dbname);
   free(relname);
   return NULL;
}
