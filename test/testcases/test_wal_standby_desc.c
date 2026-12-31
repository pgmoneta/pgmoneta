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

#include <pgmoneta.h>
#include <mctf.h>
#include <security.h>
#include <tscommon.h>
#include <utils.h>
#include <walfile/pg_control.h>
#include <walfile/rmgr.h>
#include <walfile/rm_generic.h>
#include <walfile/rm_standby.h>
#include <walfile/rm_xlog.h>
#include <walfile/wal_reader.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

MCTF_TEST(test_standby_desc_main_data_len)
{
   struct decoded_xlog_record record;
   char* data = NULL;
   char* description = NULL;
   struct xl_invalidations* inval = NULL;
   struct xl_standby_locks* locks = NULL;
   struct xl_running_xacts_v18* running = NULL;

   memset(&record, 0, sizeof(record));
   data = calloc(1, 512);
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "alloc failed");
   record.main_data = data;

   /* INVALIDATIONS with two catcache messages */
   inval = (struct xl_invalidations*)data;
   inval->nmsgs = 2;
   inval->msgs[0].id = 55;
   inval->msgs[1].id = 54;
   record.header.xl_info = XLOG_INVALIDATIONS;
   record.main_data_len = offsetof(struct xl_invalidations, msgs) + 2 * sizeof(union shared_invalidation_message);
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "inval msgs: catcache 55 catcache 54") != NULL, cleanup,
               "valid invalidation messages must be described");
   free(description);
   description = NULL;

   /* More messages than the main data holds: must not be read */
   inval->nmsgs = 112;
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of invalidation messages: 112") != NULL &&
                  strstr(description, "catcache") == NULL,
               cleanup, "an nmsgs that does not fit must be reported, not read");
   free(description);
   description = NULL;

   /* Negative message count */
   inval->nmsgs = -1;
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of invalidation messages: -1") != NULL, cleanup,
               "a negative nmsgs must be reported");
   free(description);
   description = NULL;

   /* LOCK with more locks than the main data holds */
   memset(data, 0, 512);
   locks = (struct xl_standby_locks*)data;
   locks->nlocks = 65537;
   record.header.xl_info = XLOG_STANDBY_LOCK;
   record.main_data_len = offsetof(struct xl_standby_locks, locks) + sizeof(struct xl_standby_lock);
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of locks: 65537") != NULL, cleanup,
               "an nlocks that does not fit must be reported, not read");
   free(description);
   description = NULL;

   /* LOCK main data too short to hold nlocks */
   record.main_data_len = 2;
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "locks") == NULL, cleanup,
               "too-short LOCK main data must not be described");
   free(description);
   description = NULL;

   /* RUNNING_XACTS: described when the fixed part is present */
   memset(data, 0, 512);
   running = (struct xl_running_xacts_v18*)data;
   running->next_xid = 100;
   running->latest_completed_xid = 99;
   running->oldest_running_xid = 98;
   record.header.xl_info = XLOG_RUNNING_XACTS;
   record.main_data_len = offsetof(struct xl_running_xacts_v18, xids);
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "100") != NULL && strstr(description, "98") != NULL, cleanup,
               "a valid RUNNING_XACTS must be described");
   free(description);
   description = NULL;

   /* RUNNING_XACTS main data too short for the fixed part */
   record.main_data_len = 8;
   description = pgmoneta_wal_standby_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "100") == NULL, cleanup,
               "too-short RUNNING_XACTS main data must not be described");

cleanup:
   free(description);
   free(data);
   MCTF_FINISH();
}
