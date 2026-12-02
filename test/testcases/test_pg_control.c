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
#include <server.h>
#include <shmem.h>
#include <tswalutils.h>
#include <utils.h>
#include <walfile.h>
#include <walfile/pg_control.h>
#include <walfile/rmgr.h>
#include <walfile/rm_standby.h>
#include <walfile/rm_xlog.h>
#include <walfile/wal_reader.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

   /* The versions sharing the v15 member. */
   enum control_file_version shared[] = {CONTROL_FILE_V15, CONTROL_FILE_V16};

   for (size_t i = 0; i < sizeof(shared) / sizeof(shared[0]); i++)
   {
      memset(&cd, 0, sizeof(cd));
      cd.version = shared[i];
      cd.data.v15.blcksz = 8192;
      cd.data.v15.relseg_size = 131072;
      cd.data.v15.data_checksum_version = 1;

      pgmoneta_control_data_page_layout(&cd, &blcksz, &relseg_size, &checksum_version);

      MCTF_ASSERT_INT_EQ(blcksz, 8192, cleanup, "wrong block size for a v15 layout");
      MCTF_ASSERT_INT_EQ(relseg_size, 131072, cleanup, "wrong segment size for a v15 layout");
      MCTF_ASSERT_INT_EQ(checksum_version, 1, cleanup, "wrong checksum version for a v15 layout");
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
   cd.version = CONTROL_FILE_V15;
   cd.data.v15.blcksz = 8192;

   pgmoneta_control_data_page_layout(&cd, &blcksz, NULL, NULL);
   MCTF_ASSERT_INT_EQ(blcksz, 8192, cleanup, "wrong block size when the rest were not wanted");

   pgmoneta_control_data_page_layout(NULL, &blcksz, NULL, NULL);
   MCTF_ASSERT_INT_EQ(blcksz, 0, cleanup, "no control data did not give zero");

cleanup:
   MCTF_FINISH();
}

/*
 * The accessor dispatches on version because the union has a member per
 * version. Versions 15 through 18 happen to put the geometry fields in the
 * same place. PostgreSQL 19's enlarged checkpoint copy moves them, so this
 * test ensures the version dispatch is materially required for beta4.
 */
MCTF_TEST(test_pg_control_layouts_still_coincide)
{
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, blcksz),
                      offsetof(struct control_file_data_v17, blcksz), cleanup,
                      "blcksz moved between v15 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, blcksz),
                      offsetof(struct control_file_data_v18, blcksz), cleanup,
                      "blcksz moved between v15 and v18");

   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, relseg_size),
                      offsetof(struct control_file_data_v17, relseg_size), cleanup,
                      "relseg_size moved between v15 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, relseg_size),
                      offsetof(struct control_file_data_v18, relseg_size), cleanup,
                      "relseg_size moved between v15 and v18");

   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, data_checksum_version),
                      offsetof(struct control_file_data_v17, data_checksum_version), cleanup,
                      "data_checksum_version moved between v15 and v17");
   MCTF_ASSERT_INT_EQ(offsetof(struct control_file_data_v15, data_checksum_version),
                      offsetof(struct control_file_data_v18, data_checksum_version), cleanup,
                      "data_checksum_version moved between v15 and v18");

   MCTF_ASSERT(offsetof(struct control_file_data_v15, blcksz) !=
                  offsetof(struct control_file_data_v19, blcksz),
               cleanup,
               "blcksz should move in the v19 beta4 layout");
   MCTF_ASSERT(offsetof(struct control_file_data_v15, data_checksum_version) !=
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

MCTF_TEST(test_server_valid_rejects_below_min_version)
{
   void* saved = shmem;
   struct main_configuration* config = NULL;

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;

   config->common.servers[0].valid = true;
   config->common.servers[0].wal_size = 16 * 1024 * 1024;
   config->common.servers[0].segment_size = 16 * 1024 * 1024;
   config->common.servers[0].block_size = 8192;

   config->common.servers[0].version = 14;
   MCTF_ASSERT(!pgmoneta_server_valid(0), cleanup, "PostgreSQL 14 server was accepted");

   config->common.servers[0].version = POSTGRESQL_MIN_VERSION;
   MCTF_ASSERT(pgmoneta_server_valid(0), cleanup, "PostgreSQL %d server was rejected", POSTGRESQL_MIN_VERSION);

cleanup:
   shmem = saved;
   free(config);
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_walfile_rejects_below_min_version)
{
   void* saved = shmem;
   struct main_configuration* config = NULL;
   struct walfile* wf = NULL;
   struct walfile* read_wf = NULL;
   char dir[] = "/tmp/pgmoneta-pg14-wal-XXXXXX";
   char path[MAX_PATH];
   bool dir_created = false;

   memset(path, 0, sizeof(path));

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   shmem = config;

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(dir), cleanup, "Failed to create temp dir");
   dir_created = true;
   pgmoneta_snprintf(path, sizeof(path), "%s%s", dir, RANDOM_WALFILE_NAME);

   wf = pgmoneta_test_generate_check_point_shutdown_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "Failed to generate WAL");

   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(wf, -1, path), 0, cleanup, "Failed to write WAL");
   MCTF_ASSERT_INT_EQ(pgmoneta_read_walfile(-1, path, &read_wf), PGMONETA_WAL_SUCCESS, cleanup,
                      "PostgreSQL 17 WAL was rejected");
   pgmoneta_destroy_walfile(read_wf);
   read_wf = NULL;

   wf->long_phd->std.xlp_magic = WAL_MAGIC_V14;
   MCTF_ASSERT_INT_EQ(pgmoneta_write_walfile(wf, -1, path), 0, cleanup, "Failed to write WAL");
   MCTF_ASSERT(pgmoneta_read_walfile(-1, path, &read_wf) != PGMONETA_WAL_SUCCESS, cleanup,
               "PostgreSQL 14 WAL was accepted");

cleanup:
   if (read_wf != NULL)
   {
      pgmoneta_destroy_walfile(read_wf);
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
   }
   if (path[0] != '\0')
   {
      unlink(path);
   }
   if (dir_created)
   {
      rmdir(dir);
   }
   shmem = saved;
   free(config);
   MCTF_FINISH();
}
