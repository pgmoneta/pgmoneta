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
#include <walfile/rm_gin.h>
#include <walfile/rm_standby.h>
#include <walfile/rm_xlog.h>
#include <walfile/wal_reader.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <walfile/rm_database.h>

/*
 * control_file_data is a union tagged by version, and the accessor picks the
 * member matching the version. Note what this test can and cannot show: as the
 * structures stand, these three fields sit at the same offset through v18.
 * PostgreSQL 19 moves them with its larger checkpoint copy, so the accessor
 * must select the matching union member.
 */
MCTF_TEST(test_pg_control_page_layout_per_version)
{
   struct control_file_data cd;
   uint32_t blcksz = 0;
   uint32_t relseg_size = 0;
   uint32_t checksum_version = 0;

   /* The versions sharing the v13 member. */
   enum control_file_version shared[] = {
      CONTROL_FILE_V13, CONTROL_FILE_V14, CONTROL_FILE_V15, CONTROL_FILE_V16};

   for (size_t i = 0; i < sizeof(shared) / sizeof(shared[0]); i++)
   {
      memset(&cd, 0, sizeof(cd));
      cd.version = shared[i];
      cd.data.v13.blcksz = 8192;
      cd.data.v13.relseg_size = 131072;
      cd.data.v13.data_checksum_version = 1;

      pgmoneta_control_data_page_layout(&cd, &blcksz, &relseg_size, &checksum_version);

      MCTF_ASSERT_INT_EQ(blcksz, 8192, cleanup, "wrong block size for a v13 layout");
      MCTF_ASSERT_INT_EQ(relseg_size, 131072, cleanup, "wrong segment size for a v13 layout");
      MCTF_ASSERT_INT_EQ(checksum_version, 1, cleanup, "wrong checksum version for a v13 layout");
   }

   memset(&cd, 0, sizeof(cd));
   cd.version = CONTROL_FILE_V17;
   cd.data.v17.blcksz = 16384;
   cd.data.v17.relseg_size = 65536;
   cd.data.v17.data_checksum_version = 1;

   pgmoneta_control_data_page_layout(&cd, &blcksz, &relseg_size, &checksum_version);

   MCTF_ASSERT_INT_EQ(blcksz, 16384, cleanup, "wrong block size for v17");
   MCTF_ASSERT_INT_EQ(relseg_size, 65536, cleanup, "wrong segment size for v17");
   MCTF_ASSERT_INT_EQ(checksum_version, 1, cleanup, "wrong checksum version for v17");

   memset(&cd, 0, sizeof(cd));
   cd.version = CONTROL_FILE_V18;
   cd.data.v18.blcksz = 8192;
   cd.data.v18.relseg_size = 131072;
   cd.data.v18.data_checksum_version = 1;

   pgmoneta_control_data_page_layout(&cd, &blcksz, &relseg_size, &checksum_version);

   MCTF_ASSERT_INT_EQ(blcksz, 8192, cleanup, "wrong block size for v18");
   MCTF_ASSERT_INT_EQ(relseg_size, 131072, cleanup, "wrong segment size for v18");
   MCTF_ASSERT_INT_EQ(checksum_version, 1, cleanup, "wrong checksum version for v18");

   memset(&cd, 0, sizeof(cd));
   cd.version = CONTROL_FILE_V19;
   cd.data.v19.blcksz = 32768;
   cd.data.v19.relseg_size = 32768;
   cd.data.v19.data_checksum_version = 1;

   pgmoneta_control_data_page_layout(&cd, &blcksz, &relseg_size, &checksum_version);

   MCTF_ASSERT_INT_EQ(blcksz, 32768, cleanup, "wrong block size for v19");
   MCTF_ASSERT_INT_EQ(relseg_size, 32768, cleanup, "wrong segment size for v19");
   MCTF_ASSERT_INT_EQ(checksum_version, 1, cleanup, "wrong checksum version for v19");

cleanup:
   MCTF_FINISH();
}

/* A cluster built without data checksums reports zero, which is what tells
 * verify there is nothing to check rather than that everything is broken. */
MCTF_TEST(test_pg_control_page_layout_checksums_off)
{
   struct control_file_data cd;
   uint32_t checksum_version = 1;

   memset(&cd, 0, sizeof(cd));
   cd.version = CONTROL_FILE_V17;
   cd.data.v17.blcksz = 8192;
   cd.data.v17.relseg_size = 131072;
   cd.data.v17.data_checksum_version = 0;

   pgmoneta_control_data_page_layout(&cd, NULL, NULL, &checksum_version);

   MCTF_ASSERT_INT_EQ(checksum_version, 0, cleanup, "checksums off was not reported as off");

cleanup:
   MCTF_FINISH();
}

/* Callers ask for only what they need. */
MCTF_TEST(test_pg_control_page_layout_accepts_null)
{
   struct control_file_data cd;
   uint32_t blcksz = 0;

   memset(&cd, 0, sizeof(cd));
   cd.version = CONTROL_FILE_V13;
   cd.data.v13.blcksz = 8192;

   pgmoneta_control_data_page_layout(&cd, &blcksz, NULL, NULL);
   MCTF_ASSERT_INT_EQ(blcksz, 8192, cleanup, "wrong block size when the rest were not wanted");

   pgmoneta_control_data_page_layout(NULL, &blcksz, NULL, NULL);
   MCTF_ASSERT_INT_EQ(blcksz, 0, cleanup, "no control data did not give zero");

cleanup:
   MCTF_FINISH();
}

/*
 * The accessor dispatches on version because the union has a member per
 * version. Versions 13 through 18 happen to put the geometry fields in the
 * same place. PostgreSQL 19's enlarged checkpoint copy moves them, so this
 * test ensures the version dispatch is materially required for beta4.
 */
MCTF_TEST(test_pg_control_layouts_still_coincide)
{
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, blcksz),
                      offsetof(struct control_file_data_v17, blcksz), cleanup,
                      "blcksz moved between v13 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, blcksz),
                      offsetof(struct control_file_data_v18, blcksz), cleanup,
                      "blcksz moved between v13 and v18");

   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, relseg_size),
                      offsetof(struct control_file_data_v17, relseg_size), cleanup,
                      "relseg_size moved between v13 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, relseg_size),
                      offsetof(struct control_file_data_v18, relseg_size), cleanup,
                      "relseg_size moved between v13 and v18");

   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, data_checksum_version),
                      offsetof(struct control_file_data_v17, data_checksum_version), cleanup,
                      "data_checksum_version moved between v13 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v13, data_checksum_version),
                      offsetof(struct control_file_data_v18, data_checksum_version), cleanup,
                      "data_checksum_version moved between v13 and v18");

   MCTF_ASSERT(offsetof(struct control_file_data_v13, blcksz) !=
                  offsetof(struct control_file_data_v19, blcksz),
               cleanup,
               "blcksz should move in the v19 beta4 layout");
   MCTF_ASSERT(offsetof(struct control_file_data_v13, data_checksum_version) !=
                  offsetof(struct control_file_data_v19, data_checksum_version),
               cleanup,
               "data_checksum_version should move in the v19 beta4 layout");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_pg19_beta4_wal_layout)
{
   MCTF_ASSERT_INT_EQ(WAL_MAGIC_V19, 0xD122, cleanup,
                      "PostgreSQL 19 beta4 WAL magic is incorrect");
   MCTF_ASSERT_INT_EQ(sizeof(struct check_point_v19), 96, cleanup,
                      "PostgreSQL 19 beta4 checkpoint layout has the wrong size");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v19, crc), 308, cleanup,
                      "PostgreSQL 19 beta4 pg_control CRC offset is incorrect");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_pg19_beta4_checkpoint_redo_description)
{
   struct decoded_xlog_record record;
   struct xl_checkpoint_redo_v19 redo = {.wal_level = WAL_LEVEL_REPLICA};
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   record.header.xl_info = XLOG_CHECKPOINT_REDO;
   record.main_data = (char*)&redo;
   record.main_data_len = sizeof(redo);

   description = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT(description != NULL, cleanup, "PostgreSQL 19 beta4 checkpoint redo was not described");
   MCTF_ASSERT(strstr(description, "wal_level replica") != NULL, cleanup,
               "PostgreSQL 19 beta4 checkpoint redo has the wrong payload or opcode");

cleanup:
   free(description);
   MCTF_FINISH();
}

/*
 * PostgreSQL 19 XLOG_LOGICAL_DECODING_STATUS_CHANGE carries a single bool.
 * xlog_desc() prints "true" or "false" and xlog_identify() names it
 * LOGICAL_DECODING_STATUS_CHANGE.
 */
MCTF_TEST(test_pg19_logical_decoding_status_change_description)
{
   struct server srv;
   struct server* saved = server_config;
   struct decoded_xlog_record record;
   bool enabled = true;
   bool disabled = false;
   char* description = NULL;
   char* enhanced = NULL;

   memset(&srv, 0, sizeof(srv));
   srv.version = 19;
   server_config = &srv;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_XLOG_ID;
   record.header.xl_info = XLOG_LOGICAL_DECODING_STATUS_CHANGE;
   record.main_data = (char*)&enabled;
   record.main_data_len = sizeof(enabled);

   description = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "logical decoding status change was not described");
   MCTF_ASSERT_STR_EQ(description, "true", cleanup, "enabled status must be described as true");

   enhanced = enhance_description(description, RM_XLOG_ID, record.header.xl_info);
   MCTF_ASSERT_PTR_NONNULL(enhanced, cleanup, "logical decoding status change was not identified");
   MCTF_ASSERT_STR_EQ(enhanced, "LOGICAL_DECODING_STATUS_CHANGE true", cleanup,
                      "logical decoding status change has the wrong record name");
   free(enhanced);
   enhanced = NULL;
   free(description);
   description = NULL;

   record.main_data = (char*)&disabled;
   record.main_data_len = sizeof(disabled);

   description = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "logical decoding status change was not described");
   MCTF_ASSERT_STR_EQ(description, "false", cleanup, "disabled status must be described as false");

cleanup:
   free(enhanced);
   free(description);
   server_config = saved;
   MCTF_FINISH();
}

/*
 * A truncated XLOG_LOGICAL_DECODING_STATUS_CHANGE record must not be read past
 * its main data, and the record is not decoded before PostgreSQL 19.
 */
MCTF_TEST(test_pg19_logical_decoding_status_change_truncated)
{
   struct server srv;
   struct server* saved = server_config;
   struct decoded_xlog_record record;
   char* payload = NULL;
   char* description = NULL;

   memset(&srv, 0, sizeof(srv));
   srv.version = 19;
   server_config = &srv;

   /* The payload byte is set, but main_data_len says the record has no data */
   payload = malloc(1);
   MCTF_ASSERT_PTR_NONNULL(payload, cleanup, "allocation failed");
   payload[0] = 1;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_XLOG_ID;
   record.header.xl_info = XLOG_LOGICAL_DECODING_STATUS_CHANGE;
   record.main_data = payload;
   record.main_data_len = 0;

   description = pgmoneta_wal_xlog_desc(pgmoneta_append(NULL, "desc:"), &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "truncated record must return the buffer");
   MCTF_ASSERT_STR_EQ(description, "desc:", cleanup, "truncated record must not decode a status");
   free(description);
   description = NULL;

   record.main_data = NULL;
   description = pgmoneta_wal_xlog_desc(pgmoneta_append(NULL, "desc:"), &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "record without main data must return the buffer");
   MCTF_ASSERT_STR_EQ(description, "desc:", cleanup, "record without main data must not decode a status");
   free(description);
   description = NULL;

   /* Before PostgreSQL 19 the opcode is unused and is not decoded */
   srv.version = 18;
   record.main_data = payload;
   record.main_data_len = 1;
   description = pgmoneta_wal_xlog_desc(pgmoneta_append(NULL, "desc:"), &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "PostgreSQL 18 record must return the buffer");
   MCTF_ASSERT_STR_EQ(description, "desc:", cleanup, "0xF0 must not be decoded before PostgreSQL 19");

cleanup:
   free(description);
   free(payload);
   server_config = saved;
   MCTF_FINISH();
}

/*
 * XLOG_END_OF_RECOVERY is laid out as { end_time, ThisTimeLineID,
 * PrevTimeLineID, wal_level }. xlog_desc() must decode the fields in that
 * order and return the description it built.
 */
MCTF_TEST(test_end_of_recovery_description)
{
   struct server srv;
   struct server* saved = server_config;
   struct decoded_xlog_record record;
   struct xl_end_of_recovery_v17 eor;
   char* description = NULL;

   memset(&srv, 0, sizeof(srv));
   srv.version = 17;
   server_config = &srv;

   memset(&eor, 0, sizeof(eor));
   eor.end_time = 0;
   eor.this_timeline_id = 2;
   eor.prev_timeline_id = 1;
   eor.wal_level = WAL_LEVEL_REPLICA;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_XLOG_ID;
   record.header.xl_info = XLOG_END_OF_RECOVERY;
   record.main_data = (char*)&eor;
   record.main_data_len = offsetof(struct xl_end_of_recovery_v17, wal_level) + sizeof(int);

   description = pgmoneta_wal_xlog_desc(NULL, &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "end of recovery was not described");
   MCTF_ASSERT(strncmp(description, "tli 2; prev tli 1; time ", strlen("tli 2; prev tli 1; time ")) == 0, cleanup,
               "end of recovery has the wrong timelines");
   MCTF_ASSERT(strstr(description, "; wal_level replica") != NULL, cleanup,
               "end of recovery has the wrong wal_level");
   free(description);
   description = NULL;

   /* A short record is not decoded */
   record.main_data_len = offsetof(struct xl_end_of_recovery_v17, wal_level);
   description = pgmoneta_wal_xlog_desc(pgmoneta_append(NULL, "desc:"), &record);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "short record must return the buffer");
   MCTF_ASSERT_STR_EQ(description, "desc:", cleanup, "short record must not be decoded");

cleanup:
   free(description);
   server_config = saved;
   MCTF_FINISH();
}

/*
 * A catalog invalidation message must be appended to the returned buffer.
 */
MCTF_TEST(test_standby_desc_catalog_invalidation)
{
   union shared_invalidation_message msgs[2];
   char* description = NULL;

   memset(msgs, 0, sizeof(msgs));
   msgs[0].cat.id = SHAREDINVALCATALOG_ID;
   msgs[0].cat.cat_id = 1259;
   msgs[1].rc.id = SHAREDINVALRELCACHE_ID;
   msgs[1].rc.rel_id = 16384;

   description = pgmoneta_wal_standby_desc_invalidations(pgmoneta_append(NULL, "desc"), 2, msgs, 0, 0, false);
   MCTF_ASSERT_PTR_NONNULL(description, cleanup, "invalidations were not described");
   MCTF_ASSERT_STR_EQ(description, "desc; inval msgs: catalog 1259 relcache 16384", cleanup,
                      "catalog invalidation is missing from the description");

cleanup:
   free(description);
   MCTF_FINISH();
}

/*
 * A Generic WAL record whose changes are all in a full-page image has no main
 * data. Describing it must not do pointer arithmetic on the NULL main data.
 */
MCTF_TEST(test_generic_desc_without_main_data)
{
   struct decoded_xlog_record record;
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   record.header.xl_rmid = RM_GENERIC_ID;
   record.main_data = NULL;
   record.main_data_len = 0;

   description = pgmoneta_wal_generic_desc(NULL, &record);
   MCTF_ASSERT(description == NULL, cleanup, "Generic record without main data must not be described");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_gin_insert_desc_block_data)
{
   struct decoded_xlog_record record;
   struct gin_xlog_insert xlrec;
   char entry[8];
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   memset(&xlrec, 0, sizeof(xlrec));
   memset(entry, 0, sizeof(entry));

   xlrec.flags = GIN_INSERT_ISLEAF;
   record.header.xl_rmid = RM_GIN_ID;
   record.header.xl_info = XLOG_GIN_INSERT;
   record.main_data = (char*)&xlrec;
   record.main_data_len = sizeof(xlrec);
   record.max_block_id = 0;
   record.blocks[0].in_use = true;

   /* No block data: must not be dereferenced */
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL, cleanup, "GIN insert must be described");
   MCTF_ASSERT(strstr(description, "isdelete") == NULL, cleanup, "No isdelete without block data");
   free(description);
   description = NULL;

   /* isDelete is read as a byte: any non-zero value is true, like pg_waldump */
   entry[offsetof(struct gin_xlog_insert_entry, isDelete)] = (char)0xFF;
   record.blocks[0].has_data = true;
   record.blocks[0].data = entry;
   record.blocks[0].data_len = sizeof(entry);
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "isdelete: T") != NULL, cleanup,
               "isDelete 0xFF must be described as T");
   free(description);
   description = NULL;

   /* Block data too short to hold isDelete: must not be read */
   record.blocks[0].data_len = offsetof(struct gin_xlog_insert_entry, isDelete);
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "isdelete") == NULL, cleanup,
               "Short block data must not be described");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_gin_vacuum_leaf_desc_block_data)
{
   struct decoded_xlog_record record;
   struct gin_xlog_vacuum_data_leaf_page leaf;
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   memset(&leaf, 0, sizeof(leaf));

   record.header.xl_rmid = RM_GIN_ID;
   record.header.xl_info = XLOG_GIN_VACUUM_DATA_LEAF_PAGE;
   record.max_block_id = 0;
   record.blocks[0].in_use = true;

   /* No image and no block data: must not be dereferenced */
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "segments") == NULL, cleanup,
               "No segments without block data");
   free(description);
   description = NULL;

   /* Valid block data with no actions */
   leaf.data.nactions = 0;
   record.blocks[0].has_data = true;
   record.blocks[0].data = (char*)&leaf;
   record.blocks[0].data_len = sizeof(leaf);
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "0 segments:") != NULL, cleanup,
               "Vacuum leaf with block data must be described");
   free(description);
   description = NULL;

   /* Block data too short to hold nactions: must not be read */
   record.blocks[0].data_len = 1;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "segments") == NULL, cleanup,
               "Short block data must not be described");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST(test_gin_insert_data_desc_block_data)
{
   struct decoded_xlog_record record;
   uint64_t main_storage[4];
   uint64_t block_storage[4];
   char* block = (char*)block_storage;
   struct gin_xlog_insert* xlrec = (struct gin_xlog_insert*)main_storage;
   uint16_t u16 = 0;
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   memset(main_storage, 0, sizeof(main_storage));
   memset(block_storage, 0, sizeof(block_storage));

   record.header.xl_info = XLOG_GIN_INSERT;
   record.main_data = (char*)main_storage;
   record.main_data_len = sizeof(struct gin_xlog_insert);
   record.max_block_id = 0;
   record.blocks[0].in_use = true;
   record.blocks[0].has_data = true;
   record.blocks[0].data = block;

   /* Leaf data page with one DELETE action */
   xlrec->flags = GIN_INSERT_ISDATA | GIN_INSERT_ISLEAF;
   u16 = 1;
   memcpy(block, &u16, sizeof(u16));
   block[2] = 5;
   block[3] = GIN_SEGMENT_DELETE;
   record.blocks[0].data_len = 4;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "1 segments: 5 (delete)") != NULL, cleanup,
               "a valid leaf action must be described");
   free(description);
   description = NULL;

   /* nactions larger than the block data: stop instead of reading on */
   u16 = 3;
   memcpy(block, &u16, sizeof(u16));
   record.blocks[0].data_len = 2;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "3 segments: (truncated)") != NULL, cleanup,
               "missing actions must not be read");
   free(description);
   description = NULL;

   /* ADDITEMS claiming 1000 items that are not there */
   u16 = 1;
   memcpy(block, &u16, sizeof(u16));
   block[2] = 0;
   block[3] = GIN_SEGMENT_ADDITEMS;
   u16 = 1000;
   memcpy(block + 4, &u16, sizeof(u16));
   record.blocks[0].data_len = 6;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "(truncated)") != NULL &&
                  strstr(description, "add 1000") == NULL,
               cleanup, "nitems that do not fit must not be read");
   free(description);
   description = NULL;

   /* INSERT segment whose posting list claims 0xFFFF bytes */
   memset(block_storage, 0, sizeof(block_storage));
   u16 = 1;
   memcpy(block, &u16, sizeof(u16));
   block[3] = GIN_SEGMENT_INSERT;
   u16 = 0xFFFF;
   memcpy(block + 4 + offsetof(struct gin_posting_list, nbytes), &u16, sizeof(u16));
   record.blocks[0].data_len = 4 + offsetof(struct gin_posting_list, bytes);
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "(truncated)") != NULL, cleanup,
               "a segment larger than the block data must not be skipped over");
   free(description);
   description = NULL;

   /* Non-leaf data page: pitem only when the block data holds it */
   memset(block_storage, 0, sizeof(block_storage));
   xlrec->flags = GIN_INSERT_ISDATA;
   record.main_data_len = sizeof(struct gin_xlog_insert) + sizeof(struct block_id_data) + sizeof(block_number);
   record.blocks[0].data_len = 4;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "pitem") == NULL, cleanup,
               "short block data must not be read as a pitem");
   free(description);
   description = NULL;

   record.blocks[0].data_len = sizeof(struct gin_xlog_insert_data_internal);
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "pitem:") != NULL, cleanup,
               "a full pitem must be described");
   free(description);
   description = NULL;

   /* Main data too short for the insert header */
   record.main_data_len = 0;
   description = pgmoneta_wal_gin_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "isdata") == NULL, cleanup,
               "too-short main data must not be described");

cleanup:
   free(description);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pg_control_read_crc_error)
{
   char dir_tmpl[] = "/tmp/pgmoneta_ctrl_XXXXXX";
   char* tmp_dir = NULL;
   char* global_dir = NULL;
   char* ctrl_path = NULL;
   struct main_configuration* config = NULL;
   struct control_file_data* cd = NULL;
   unsigned char buf[PG_CONTROL_MAX_SAFE_SIZE];
   uint32_t pg_ctrl_ver = 1700;
   uint32_t crc = 0;
   uint32_t bad_crc = 0;
   int saved_version = 0;
   bool have_saved_version = false;
   FILE* f = NULL;

   pgmoneta_test_setup();

   tmp_dir = mkdtemp(dir_tmpl);
   MCTF_ASSERT_PTR_NONNULL(tmp_dir, cleanup, "failed to create temp directory");

   global_dir = pgmoneta_append(global_dir, tmp_dir);
   global_dir = pgmoneta_append(global_dir, "/global");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(global_dir), 0, cleanup, "failed to create global directory");

   ctrl_path = pgmoneta_append(ctrl_path, global_dir);
   ctrl_path = pgmoneta_append(ctrl_path, "/pg_control");

   memset(buf, 0, sizeof(buf));
   memcpy(buf + 8, &pg_ctrl_ver, sizeof(pg_ctrl_ver));
   MCTF_ASSERT_INT_EQ(pgmoneta_init_crc32c(&crc), 0, cleanup, "crc init failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_create_crc32c_buffer(buf, offsetof(struct control_file_data_v17, crc), &crc), 0, cleanup, "crc compute failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_finalize_crc32c(&crc), 0, cleanup, "crc finalize failed");
   bad_crc = ~crc;
   memcpy(buf + offsetof(struct control_file_data_v17, crc), &bad_crc, sizeof(bad_crc));

   f = fopen(ctrl_path, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to open pg_control for writing");
   MCTF_ASSERT(fwrite(buf, 1, sizeof(buf), f) == sizeof(buf), cleanup, "failed to write pg_control");
   fclose(f);
   f = NULL;

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shmem config is NULL");
   saved_version = config->common.servers[0].version;
   have_saved_version = true;
   config->common.servers[0].version = 17;

   MCTF_ASSERT(pgmoneta_read_control_data(0, tmp_dir, &cd) != 0, cleanup, "invalid CRC control file must fail");
   MCTF_ASSERT_PTR_NULL(cd, cleanup, "controldata must be NULL on CRC failure");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   if (have_saved_version && config != NULL)
   {
      config->common.servers[0].version = saved_version;
   }
   free(cd);
   free(ctrl_path);
   free(global_dir);
   if (tmp_dir != NULL)
   {
      pgmoneta_delete_directory(tmp_dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_database_desc_main_data_len)
{
   struct decoded_xlog_record record;
   struct server srv;
   struct server* saved = server_config;
   uint32_t data[4]; /* db_id, ntablespaces, tablespace_ids[2] */
   char* description = NULL;

   memset(&record, 0, sizeof(record));
   memset(&srv, 0, sizeof(srv));
   srv.version = 16;
   server_config = &srv;

   data[0] = 16384;
   data[1] = 2;
   data[2] = 1663;
   data[3] = 1664;
   record.header.xl_info = XLOG_DBASE_DROP_V17;
   record.main_data = (char*)data;
   record.main_data_len = sizeof(data);

   /* Valid DROP: both tablespaces are described */
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "dir 1663/16384 1664/16384") != NULL, cleanup,
               "a valid DROP must list both tablespaces");
   free(description);
   description = NULL;

   /* More tablespaces than the main data holds: must not be read */
   data[1] = 65537;
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of tablespaces: 65537") != NULL, cleanup,
               "a count that does not fit must be reported, not read");
   free(description);
   description = NULL;

   /* Negative count */
   data[1] = 0xFFFFFFFF;
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of tablespaces: -1") != NULL, cleanup,
               "a negative count must be reported");
   free(description);
   description = NULL;

   /* Main data too short to hold ntablespaces */
   data[1] = 2;
   record.main_data_len = 4;
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "dir") == NULL, cleanup,
               "too-short main data must not be described");
   free(description);
   description = NULL;

   /* Before PostgreSQL 15 the DROP record uses the same layout */
   srv.version = 14;
   data[1] = 65537;
   record.header.xl_info = XLOG_DBASE_DROP;
   record.main_data_len = sizeof(data);
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description != NULL && strstr(description, "invalid number of tablespaces: 65537") != NULL, cleanup,
               "the pre-15 DROP path must check the count too");
   free(description);
   description = NULL;

   /* CREATE with main data shorter than its struct */
   srv.version = 16;
   record.header.xl_info = XLOG_DBASE_CREATE_FILE_COPY;
   record.main_data_len = 8;
   description = pgmoneta_wal_database_desc(NULL, &record);
   MCTF_ASSERT(description == NULL || strstr(description, "copy dir") == NULL, cleanup,
               "a too-short CREATE must not be described");

cleanup:
   server_config = saved;
   free(description);
   MCTF_FINISH();
}
