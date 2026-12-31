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
#include <utils.h>
#include <walfile/rmgr.h>
#include <walfile/rm_xact.h>
#include <walfile/wal_reader.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Build a COMMIT or ABORT main data area with one dropped stats item followed
 * by either one catcache invalidation (id 7) or a two-phase xid (777).
 * PostgreSQL 15 to 17 write a 12 byte stats item, 18 and later 16 bytes.
 */
static uint32_t
build_xact_record(char* data, int version, uint32_t xinfo)
{
   uint32_t off = 0;
   int32_t one = 1;
   uint32_t item[4] = {2, 5, 16384, 0}; /* kind, dboid, objid (lo, hi) */
   union shared_invalidation_message msg;
   transaction_id xid = 777;

   memset(data, 0, 128);
   off += sizeof(timestamp_tz);
   memcpy(data + off, &xinfo, sizeof(xinfo));
   off += sizeof(xinfo);

   memcpy(data + off, &one, sizeof(one));
   off += sizeof(one);
   memcpy(data + off, item, version >= 18 ? 16 : 12);
   off += version >= 18 ? 16 : 12;

   if (xinfo & XACT_XINFO_HAS_INVALS)
   {
      memset(&msg, 0, sizeof(msg));
      msg.id = 7;
      memcpy(data + off, &one, sizeof(one));
      off += sizeof(one);
      memcpy(data + off, &msg, sizeof(msg));
      off += sizeof(msg);
   }

   if (xinfo & XACT_XINFO_HAS_TWOPHASE)
   {
      memcpy(data + off, &xid, sizeof(xid));
      off += sizeof(xid);
   }

   return off;
}

static char*
describe_xact(int version, uint8_t info, uint32_t xinfo)
{
   struct server srv;
   struct server* saved = server_config;
   struct decoded_xlog_record record;
   uint64_t data[16];
   char* description = NULL;

   memset(&srv, 0, sizeof(srv));
   srv.version = version;
   server_config = &srv;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_XACT_ID;
   record.header.xl_info = info | XLOG_XACT_HAS_INFO;
   record.main_data = (char*)data;
   record.main_data_len = build_xact_record((char*)data, version, xinfo);

   description = pgmoneta_wal_xact_desc(pgmoneta_append(NULL, ""), &record);

   server_config = saved;
   return description;
}

MCTF_TEST(test_xact_commit_dropped_stats_invals)
{
   int versions[] = {17, 18};
   char* description = NULL;

   for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++)
   {
      description = describe_xact(versions[i], XLOG_XACT_COMMIT,
                                  XACT_XINFO_HAS_DROPPED_STATS | XACT_XINFO_HAS_INVALS);
      MCTF_ASSERT_PTR_NONNULL(description, cleanup, "commit was not described");
      MCTF_ASSERT(strstr(description, "; inval msgs: catcache 7") != NULL, cleanup,
                  "invalidations after dropped stats are read from the wrong offset");
      free(description);
      description = NULL;
   }

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_xact_abort_prepared_dropped_stats_twophase)
{
   int versions[] = {17, 18};
   char* description = NULL;

   for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++)
   {
      description = describe_xact(versions[i], XLOG_XACT_ABORT_PREPARED,
                                  XACT_XINFO_HAS_DROPPED_STATS | XACT_XINFO_HAS_TWOPHASE);
      MCTF_ASSERT_PTR_NONNULL(description, cleanup, "abort was not described");
      MCTF_ASSERT(strncmp(description, "777: ", 5) == 0, cleanup,
                  "two-phase xid after dropped stats is read from the wrong offset");
      free(description);
      description = NULL;
   }

cleanup:
   free(description);
   MCTF_FINISH();
}

static uint32_t
xact_put(char* data, uint32_t off, const void* value, size_t size)
{
   memcpy(data + off, value, size);
   return off + (uint32_t)size;
}

static char*
describe_xact_raw(int version, uint8_t info, char* data, uint32_t len)
{
   struct server srv;
   struct server* saved = server_config;
   struct decoded_xlog_record record;
   char* description = NULL;

   memset(&srv, 0, sizeof(srv));
   srv.version = version;
   server_config = &srv;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_XACT_ID;
   record.header.xl_info = info;
   record.main_data = data;
   record.main_data_len = len;

   description = pgmoneta_wal_xact_desc(pgmoneta_append(NULL, ""), &record);

   server_config = saved;
   return description;
}

/* xact_time, xinfo and one count, optionally followed by one 4 byte item (555) */
static uint32_t
build_counted(char* data, uint32_t xinfo, int32_t count, bool with_item)
{
   uint32_t off = sizeof(timestamp_tz);
   uint32_t item = 555;

   memset(data, 0, 128);
   off = xact_put(data, off, &xinfo, sizeof(xinfo));
   off = xact_put(data, off, &count, sizeof(count));
   if (with_item)
   {
      off = xact_put(data, off, &item, sizeof(item));
   }
   return off;
}

MCTF_TEST(test_xact_commit_abort_counts_checked)
{
   int versions[] = {14, 16};
   uint64_t storage[16];
   char* data = (char*)storage;
   char* description = NULL;
   uint32_t len = 0;
   uint32_t xinfo = 0;
   uint32_t xid = 777;

   for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++)
   {
      int v = versions[i];

      /* A valid subxact list is described */
      len = build_counted(data, XACT_XINFO_HAS_SUBXACTS, 1, true);
      description = describe_xact_raw(v, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "subxacts: 555") != NULL &&
                     strstr(description, "truncated") == NULL,
                  cleanup, "a valid subxact list must be described");
      free(description);
      description = NULL;

      /* nsubxacts larger than the main data */
      len = build_counted(data, XACT_XINFO_HAS_SUBXACTS, 1000, false);
      description = describe_xact_raw(v, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL &&
                     strstr(description, "subxacts") == NULL,
                  cleanup, "an nsubxacts that does not fit must not be read");
      free(description);
      description = NULL;

      /* nrels larger than the main data */
      len = build_counted(data, XACT_XINFO_HAS_RELFILENODES, 1000, false);
      description = describe_xact_raw(v, XLOG_XACT_ABORT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "an nrels that does not fit must not be read");
      free(description);
      description = NULL;

      /* nmsgs larger than the main data */
      len = build_counted(data, XACT_XINFO_HAS_INVALS, 1000, false);
      description = describe_xact_raw(v, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "an nmsgs that does not fit must not be read");
      free(description);
      description = NULL;

      /* Negative count */
      len = build_counted(data, XACT_XINFO_HAS_SUBXACTS, -1, false);
      description = describe_xact_raw(v, XLOG_XACT_ABORT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "a negative count must be rejected");
      free(description);
      description = NULL;

      /* GID without a terminator inside the main data */
      memset(storage, 0, sizeof(storage));
      xinfo = XACT_XINFO_HAS_TWOPHASE | XACT_XINFO_HAS_GID;
      len = sizeof(timestamp_tz);
      len = xact_put(data, len, &xinfo, sizeof(xinfo));
      len = xact_put(data, len, &xid, sizeof(xid));
      len = xact_put(data, len, "AAAA", 4);
      description = describe_xact_raw(v, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "an unterminated GID must not be read past the main data");
      free(description);
      description = NULL;

      /* Origin flag set but no origin data */
      memset(storage, 0, sizeof(storage));
      xinfo = XACT_XINFO_HAS_ORIGIN;
      len = xact_put(data, sizeof(timestamp_tz), &xinfo, sizeof(xinfo));
      description = describe_xact_raw(v, XLOG_XACT_COMMIT | XLOG_XACT_HAS_INFO, data, len);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "a missing origin must not be read");
      free(description);
      description = NULL;

      /* Main data shorter than xact_time */
      description = describe_xact_raw(v, XLOG_XACT_COMMIT, data, 4);
      MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
                  "main data shorter than xact_time must not be read");
      free(description);
      description = NULL;
   }

   /* PostgreSQL 15 and later: dropped stats count larger than the main data */
   len = build_counted(data, XACT_XINFO_HAS_DROPPED_STATS, 1000, false);
   description = describe_xact_raw(16, XLOG_XACT_ABORT | XLOG_XACT_HAS_INFO, data, len);
   MCTF_ASSERT(description != NULL && strstr(description, "(truncated record)") != NULL, cleanup,
               "an nitems that does not fit must not be read");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_xact_assignment_invals_counts_checked)
{
   uint64_t storage[16];
   char* data = (char*)storage;
   char* description = NULL;
   uint32_t len = 0;
   uint32_t u32 = 0;
   int32_t count = 0;
   union shared_invalidation_message msg;

   /* ASSIGNMENT with one subxact */
   memset(storage, 0, sizeof(storage));
   u32 = 9;
   len = xact_put(data, 0, &u32, sizeof(u32));
   count = 1;
   len = xact_put(data, len, &count, sizeof(count));
   u32 = 10;
   len = xact_put(data, len, &u32, sizeof(u32));
   description = describe_xact_raw(16, XLOG_XACT_ASSIGNMENT, data, len);
   MCTF_ASSERT(description != NULL && strstr(description, "xtop 9: subxacts: 10") != NULL, cleanup,
               "a valid assignment must be described");
   free(description);
   description = NULL;

   /* nsubxacts larger than the main data */
   count = 1000;
   memcpy(data + sizeof(uint32_t), &count, sizeof(count));
   description = describe_xact_raw(16, XLOG_XACT_ASSIGNMENT, data, len);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of subxacts: 1000") != NULL, cleanup,
               "an nsubxacts that does not fit must be reported, not read");
   free(description);
   description = NULL;

   /* Shorter than the assignment header */
   description = describe_xact_raw(16, XLOG_XACT_ASSIGNMENT, data, 4);
   MCTF_ASSERT(description == NULL || strstr(description, "xtop") == NULL, cleanup,
               "a too-short assignment must not be described");
   free(description);
   description = NULL;

   /* INVALIDATIONS with one catcache message */
   memset(storage, 0, sizeof(storage));
   memset(&msg, 0, sizeof(msg));
   msg.id = 7;
   count = 1;
   memcpy(data, &count, sizeof(count));
   memcpy(data + MIN_SIZE_OF_XACT_INVALS, &msg, sizeof(msg));
   len = (uint32_t)(MIN_SIZE_OF_XACT_INVALS + sizeof(msg));
   description = describe_xact_raw(16, XLOG_XACT_INVALIDATIONS, data, len);
   MCTF_ASSERT(description != NULL && strstr(description, "inval msgs: catcache 7") != NULL, cleanup,
               "valid invalidations must be described");
   free(description);
   description = NULL;

   /* nmsgs larger than the main data */
   count = 1000;
   memcpy(data, &count, sizeof(count));
   description = describe_xact_raw(16, XLOG_XACT_INVALIDATIONS, data, len);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of invalidation messages: 1000") != NULL, cleanup,
               "an nmsgs that does not fit must be reported, not read");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_xact_prepare_oversized_gid)
{
   int versions[] = {14, 15};
   char expected_gid[217];
   char* description = NULL;
   char* truncated_buf = NULL;

   memset(expected_gid, 'A', sizeof(expected_gid) - 1);
   expected_gid[sizeof(expected_gid) - 1] = '\0';

   for (size_t i = 0; i < sizeof(versions) / sizeof(versions[0]); i++)
   {
      struct server srv;
      struct server* saved = server_config;
      struct decoded_xlog_record record;
      uint64_t data[64];
      char* buf = (char*)data;
      size_t hdr_size = MAXALIGN(sizeof(struct xl_xact_prepare));
      uint16_t gidlen = 216;

      memset(&srv, 0, sizeof(srv));
      srv.version = versions[i];
      server_config = &srv;

      memset(data, 0, sizeof(data));
      if (versions[i] == 14)
      {
         struct xl_xact_prepare_v14* xlrec = (struct xl_xact_prepare_v14*)buf;
         xlrec->xid = 42;
         xlrec->gidlen = gidlen;
      }
      else
      {
         struct xl_xact_prepare_v15* xlrec = (struct xl_xact_prepare_v15*)buf;
         xlrec->xid = 42;
         xlrec->gidlen = gidlen;
      }
      memset(buf + hdr_size, 'A', gidlen);

      memset(&record, 0, sizeof(record));
      record.header.xl_rmid = RM_XACT_ID;
      record.header.xl_info = XLOG_XACT_PREPARE | XLOG_XACT_HAS_INFO;
      record.main_data = buf;
      record.main_data_len = (uint32_t)(hdr_size + MAXALIGN(gidlen));

      description = pgmoneta_wal_xact_desc(pgmoneta_append(NULL, ""), &record);
      MCTF_ASSERT_PTR_NONNULL(description, cleanup, "prepare was not described");
      MCTF_ASSERT(strstr(description, expected_gid) != NULL, cleanup, "full GID missing from description");
      free(description);
      description = NULL;

      /* Record whose gidlen exceeds main_data_len must be rejected without over-reading */
      truncated_buf = malloc(hdr_size + 16);
      MCTF_ASSERT_PTR_NONNULL(truncated_buf, cleanup, "malloc truncated_buf failed");
      memset(truncated_buf, 0, hdr_size + 16);
      if (versions[i] == 14)
      {
         struct xl_xact_prepare_v14* xlrec = (struct xl_xact_prepare_v14*)truncated_buf;
         xlrec->xid = 42;
         xlrec->gidlen = gidlen;
      }
      else
      {
         struct xl_xact_prepare_v15* xlrec = (struct xl_xact_prepare_v15*)truncated_buf;
         xlrec->xid = 42;
         xlrec->gidlen = gidlen;
      }
      memset(truncated_buf + hdr_size, 'A', 16);

      memset(&record, 0, sizeof(record));
      record.header.xl_rmid = RM_XACT_ID;
      record.header.xl_info = XLOG_XACT_PREPARE | XLOG_XACT_HAS_INFO;
      record.main_data = truncated_buf;
      record.main_data_len = (uint32_t)(hdr_size + 16);

      description = pgmoneta_wal_xact_desc(pgmoneta_append(NULL, "prepare: "), &record);
      server_config = saved;

      MCTF_ASSERT_PTR_NONNULL(description, cleanup, "truncated prepare should not return NULL");
      MCTF_ASSERT(strcmp(description, "prepare: ") == 0, cleanup, "truncated prepare should leave description unchanged");
      MCTF_ASSERT(strstr(description, "AAAA") == NULL, cleanup, "out-of-bounds GID must not be read");
      free(description);
      description = NULL;
      free(truncated_buf);
      truncated_buf = NULL;
   }

cleanup:
   free(truncated_buf);
   free(description);
   MCTF_FINISH();
}
