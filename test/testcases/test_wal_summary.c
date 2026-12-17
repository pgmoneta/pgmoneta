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

// pgmoneta

#include <pgmoneta.h>
#include <brt.h>
#include <configuration.h>
#include <deque.h>
#include <json.h>
#include <logging.h>
#include <management.h>
#include <network.h>
#include <security.h>
#include <server.h>
#include <shmem.h>
#include <tsclient.h>
#include <tscommon.h>
#include <tswalutils.h>
#include <utils.h>
#include <value.h>
#include <wal.h>
#include <walfile.h>
#include <walbridge/wal_store.h>
#include <walfile/pg_control.h>
#include <walfile/rm_database.h>
#include <walfile/rmgr.h>
#include <walfile/wal_reader.h>
#include <walfile/wal_summary.h>
#include <mctf.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Forward declarations for helper functions */
static int pgmoneta_test_server_info_check(int srv);
static void cleanup_connections(SSL** srv_ssl, int* srv_socket, SSL** custom_user_ssl, int* custom_user_socket);

static bool shmem_allocated = false;

MCTF_MODULE_SETUP(wal_summary)
{
   if (shmem == NULL)
   {
      pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &shmem);
      memset(shmem, 0, sizeof(struct main_configuration));
      shmem_allocated = true;
   }
}

MCTF_MODULE_TEARDOWN(wal_summary)
{
   if (shmem_allocated && shmem != NULL)
   {
      pgmoneta_destroy_shared_memory(shmem, sizeof(struct main_configuration));
      shmem = NULL;
      shmem_allocated = false;
   }
}

MCTF_TEST(test_pgmoneta_wal_summary)
{
   char* summary_dir = NULL;
   const char* base_dir = NULL;
   struct main_configuration* config = NULL;
   SSL* srv_ssl = NULL;
   int srv_socket = -1;
   int srv_usr_index = -1;
   SSL* custom_user_ssl = NULL;
   int custom_user_socket = -1;
   xlog_rec_ptr s_lsn = 0;
   xlog_rec_ptr e_lsn = 0;
   uint32_t tli = 0;
   char* wal_dir = NULL;
   struct query_response* qr = NULL;
   block_ref_table* brt = NULL;
   char* summary_file_path = NULL;
   block_ref_table* verify_brt = NULL;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   // find the corresponding user's index of the given server

   for (int i = 0; i < config->common.number_of_users; i++)
   {
      if (!strcmp(config->common.servers[PRIMARY_SERVER].username, config->common.users[i].username))
      {
         srv_usr_index = i;
         break;
      }
   }
   MCTF_ASSERT(srv_usr_index >= 0, cleanup, "user associated with primary server not found");

   // establish a connection to repl user, with replication flag not set

   MCTF_ASSERT(pgmoneta_server_authenticate(PRIMARY_SERVER, "postgres", config->common.users[srv_usr_index].username, config->common.users[srv_usr_index].password, false, &srv_ssl, &srv_socket) == 0, cleanup, "failed to authenticate with primary server - check connection and credentials");

   // establish a connection to custom myuser
   // Note: Password is "mypass" as set in test/check.sh (PG_USER_PASSWORD=mypass)
   // pg_hba.conf uses "trust" for PG_USER_NAME, so password shouldn't matter, but we use correct one

   MCTF_ASSERT(pgmoneta_test_connect_user(&custom_user_ssl, &custom_user_socket) == 0, cleanup, "failed to authenticate with custom user - check user configuration");

   // Get server info - this returns void, so we check validity after

   pgmoneta_server_info(PRIMARY_SERVER, srv_ssl, srv_socket);
   MCTF_ASSERT(pgmoneta_test_server_info_check(PRIMARY_SERVER) == 0, cleanup, "server info check failed - server may not be properly initialized");

   // get the starting lsn for summary

   MCTF_ASSERT(pgmoneta_server_checkpoint(PRIMARY_SERVER, srv_ssl, srv_socket, &s_lsn, &tli) == 0, cleanup, "failed to get starting LSN - checkpoint operation failed");

   // Create a table (drop if exists to ensure clean state)

   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, custom_user_ssl, custom_user_socket, "DROP TABLE IF EXISTS t1;", &qr) == 0, cleanup, "failed to drop existing table - database query execution failed");
   pgmoneta_test_cleanup_query_response(&qr);

   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, custom_user_ssl, custom_user_socket, "CREATE TABLE t1 (id int);", &qr) == 0, cleanup, "failed to create table - database query execution failed");
   pgmoneta_test_cleanup_query_response(&qr);

   // Insert some tuples

   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, custom_user_ssl, custom_user_socket, "INSERT INTO t1 SELECT GENERATE_SERIES(1, 800);", &qr) == 0, cleanup, "failed to insert data - database query execution failed");
   pgmoneta_test_cleanup_query_response(&qr);

   // get the ending lsn for summary

   MCTF_ASSERT(pgmoneta_server_checkpoint(PRIMARY_SERVER, srv_ssl, srv_socket, &e_lsn, &tli) == 0, cleanup, "failed to get ending LSN - checkpoint operation failed");

   // Switch the wal segment so that records won't appear in partial segments

   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, srv_ssl, srv_socket, "SELECT pg_switch_wal();", &qr) == 0, cleanup, "failed to switch WAL - WAL operation failed");
   pgmoneta_test_cleanup_query_response(&qr);

   // Create summary directory in the base_dir of a server if not already present

   summary_dir = pgmoneta_get_server_summary(PRIMARY_SERVER);
   MCTF_ASSERT_PTR_NONNULL(summary_dir, cleanup, "summary directory path is null");
   MCTF_ASSERT(pgmoneta_mkdir(summary_dir) == 0, cleanup, "failed to create summary directory - filesystem operation failed");

   wal_dir = pgmoneta_get_server_wal(PRIMARY_SERVER);
   MCTF_ASSERT_PTR_NONNULL(wal_dir, cleanup, "wal directory path is null");

   MCTF_ASSERT(e_lsn >= s_lsn, cleanup, "ending LSN must be >= starting LSN");
   MCTF_ASSERT(pgmoneta_summarize_wal(PRIMARY_SERVER, wal_dir, s_lsn, e_lsn, &brt) == 0, cleanup, "failed to summarize WAL - WAL summarization operation failed");

   // Verify BRT was created and contains data

   MCTF_ASSERT_PTR_NONNULL(brt, cleanup, "BRT should not be null after summarization");
   MCTF_ASSERT_PTR_NONNULL(brt->table, cleanup, "BRT table should not be null");
   // After creating table and inserting 800 rows, we should have at least one entry in the BRT

   MCTF_ASSERT(brt->table->size > 0, cleanup, "BRT should contain entries after WAL summarization");

   MCTF_ASSERT(pgmoneta_wal_summary_save(PRIMARY_SERVER, s_lsn, e_lsn, brt) == 0, cleanup, "failed to save WAL summary - file I/O operation failed");

   // Verify the summary file was actually created on disk

   char hex[128] = {0};

   pgmoneta_snprintf(hex, sizeof(hex), "%08X%08X%08X%08X", (uint32_t)(s_lsn >> 32), (uint32_t)s_lsn, (uint32_t)(e_lsn >> 32), (uint32_t)e_lsn);
   summary_file_path = pgmoneta_append(summary_file_path, summary_dir);
   if (!pgmoneta_ends_with(summary_dir, "/"))
   {
      summary_file_path = pgmoneta_append_char(summary_file_path, '/');
   }
   summary_file_path = pgmoneta_append(summary_file_path, hex);

   MCTF_ASSERT_PTR_NONNULL(summary_file_path, cleanup, "summary file path is null");
   MCTF_ASSERT(pgmoneta_exists(summary_file_path), cleanup, "summary file should exist on disk after save");
   MCTF_ASSERT(pgmoneta_is_file(summary_file_path), cleanup, "summary file should be a regular file");

   // Verify we can read the summary file back and it matches what we wrote

   MCTF_ASSERT(pgmoneta_brt_read(summary_file_path, &verify_brt) == 0, cleanup, "failed to read BRT from summary file - file I/O operation failed");

   // Verify the read BRT is valid and matches what we wrote

   MCTF_ASSERT_PTR_NONNULL(verify_brt, cleanup, "BRT read from file should not be null");
   MCTF_ASSERT_PTR_NONNULL(verify_brt->table, cleanup, "read BRT table should not be null");
   MCTF_ASSERT(verify_brt->table->size == brt->table->size, cleanup, "read BRT size should match written BRT size");
   MCTF_ASSERT(verify_brt->table->size > 0, cleanup, "read BRT should contain entries");

   // Verify the summary file has content (not empty)

   struct stat file_stat;
   MCTF_ASSERT(stat(summary_file_path, &file_stat) == 0, cleanup, "failed to stat summary file");
   MCTF_ASSERT(file_stat.st_size > 0, cleanup, "summary file should not be empty");

cleanup:
   if (verify_brt != NULL)
   {
      pgmoneta_brt_destroy(verify_brt);
      verify_brt = NULL;
   }
   if (brt != NULL)
   {
      pgmoneta_brt_destroy(brt);
      brt = NULL;
   }
   pgmoneta_test_cleanup_query_response(&qr);
   cleanup_connections(&srv_ssl, &srv_socket, &custom_user_ssl, &custom_user_socket);
   if (summary_file_path != NULL)
   {
      free(summary_file_path);
      summary_file_path = NULL;
   }
   if (srv_ssl != NULL)
   {
      SSL_free(srv_ssl);
      srv_ssl = NULL;
   }
   if (custom_user_ssl != NULL)
   {
      SSL_free(custom_user_ssl);
      custom_user_ssl = NULL;
   }
   if (summary_dir != NULL)
   {
      free(summary_dir);
      summary_dir = NULL;
   }
   if (wal_dir != NULL)
   {
      free(wal_dir);
      wal_dir = NULL;
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_management_walinfo_recent_records)
{
   SSL* replication_ssl = NULL;
   SSL* user_ssl = NULL;
   int replication_socket = -1;
   int user_socket = -1;
   int replication_user = -1;
   struct main_configuration* config = NULL;
   struct query_response* query = NULL;
   struct json* reply = NULL;
   struct json* response = NULL;
   struct json* records = NULL;
   struct json_iterator* iter = NULL;
   uint64_t marker[2] = {0};
   bool seen_newest = false;
   bool seen_older = false;
   bool ordered = true;
   uint64_t previous_lsn = UINT64_MAX;
   char* inserts[] = {
      "INSERT INTO mcp_walinfo_test SELECT generate_series(1, 4000);",
      "INSERT INTO mcp_walinfo_test VALUES (4002);"};

   pgmoneta_test_setup();
   MCTF_ASSERT(pgmoneta_tsclient_walinfo("invalid_server", MANAGEMENT_ERROR_WALINFO_NOSERVER, NULL) == 0,
               cleanup, "walinfo should reject an unknown server");
   config = (struct main_configuration*)shmem;
   for (int i = 0; i < config->common.number_of_users; i++)
   {
      if (!strcmp(config->common.servers[PRIMARY_SERVER].username, config->common.users[i].username))
      {
         replication_user = i;
         break;
      }
   }
   MCTF_ASSERT(replication_user >= 0, cleanup, "replication user is missing");
   MCTF_ASSERT(pgmoneta_server_authenticate(PRIMARY_SERVER, "postgres", config->common.users[replication_user].username,
                                            config->common.users[replication_user].password, false,
                                            &replication_ssl, &replication_socket) == 0,
               cleanup, "replication user authentication failed");
   MCTF_ASSERT(pgmoneta_test_connect_user(&user_ssl, &user_socket) == 0, cleanup, "test user authentication failed");
   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, user_ssl, user_socket,
                                           "CREATE TABLE IF NOT EXISTS mcp_walinfo_test (id int);", &query) == 0,
               cleanup, "could not create the WAL fixture table");
   pgmoneta_test_cleanup_query_response(&query);
   MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, replication_ssl, replication_socket,
                                           "SELECT pg_switch_wal();", &query) == 0,
               cleanup, "could not start a fresh WAL segment");
   pgmoneta_test_cleanup_query_response(&query);

   for (int i = 0; i < 2; i++)
   {
      MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, user_ssl, user_socket, inserts[i], &query) == 0,
                  cleanup, "could not generate WAL records");
      pgmoneta_test_cleanup_query_response(&query);
      MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, user_ssl, user_socket,
                                              "INSERT INTO mcp_walinfo_test VALUES (0) RETURNING pg_current_xact_id();",
                                              &query) == 0,
                  cleanup, "could not write the transaction marker");
      char* xid = pgmoneta_query_response_get_data(query, 0);
      MCTF_ASSERT_PTR_NONNULL(xid, cleanup, "missing transaction marker");
      marker[i] = strtoull(xid, NULL, 10) & UINT32_MAX;
      pgmoneta_test_cleanup_query_response(&query);
      MCTF_ASSERT(pgmoneta_test_execute_query(PRIMARY_SERVER, replication_ssl, replication_socket,
                                              "SELECT pg_switch_wal();", &query) == 0,
                  cleanup, "could not finish the WAL segment");
      pgmoneta_test_cleanup_query_response(&query);
   }

   for (int attempt = 0; attempt < 60 && !seen_newest; attempt++)
   {
      MCTF_ASSERT(pgmoneta_tsclient_walinfo("primary", 0, &reply) == 0, cleanup, "walinfo request failed");
      response = (struct json*)pgmoneta_json_get(reply, MANAGEMENT_CATEGORY_RESPONSE);
      records = (struct json*)pgmoneta_json_get(response, "WAL");
      MCTF_ASSERT(pgmoneta_json_iterator_create(records, &iter) == 0, cleanup, "missing WAL record array");
      seen_older = false;
      ordered = true;
      previous_lsn = UINT64_MAX;
      while (pgmoneta_json_iterator_next(iter))
      {
         struct json* entry = (struct json*)pgmoneta_json_get((struct json*)iter->value->data, "Record");
         uint64_t lsn = pgmoneta_json_get(entry, "EndLSN");
         uint64_t xid = pgmoneta_json_get(entry, "Xid");
         if (lsn != 0)
         {
            ordered = ordered && lsn < previous_lsn;
            previous_lsn = lsn;
         }
         seen_newest = seen_newest || xid == marker[1];
         seen_older = seen_older || xid == marker[0];
      }
      pgmoneta_json_iterator_destroy(iter);
      iter = NULL;
      if (!seen_newest)
      {
         pgmoneta_json_destroy(reply);
         reply = NULL;
         SLEEP(500000000L);
      }
   }
   MCTF_ASSERT(seen_newest, cleanup, "walinfo did not see the latest archived transaction");
   MCTF_ASSERT(seen_older, cleanup, "the newest record in the older segment was dropped");
   MCTF_ASSERT(ordered, cleanup, "WAL records should be ordered newest first");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(records), 2000, cleanup, "unexpected WAL record count");
   MCTF_ASSERT(pgmoneta_json_get(response, "Truncated"), cleanup, "a limited WAL response should be marked truncated");

cleanup:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(reply);
   pgmoneta_test_cleanup_query_response(&query);
   cleanup_connections(&replication_ssl, &replication_socket, &user_ssl, &user_socket);
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_management_walinfo_cross_segment_record)
{
   char temporary[MAX_PATH];
   char* base_dir = NULL;
   struct main_configuration* config = NULL;
   char* wal_dir = NULL;
   char path[MAX_PATH];
   char* seg1 = NULL;
   char* seg2 = NULL;
   char* split_logical = NULL;
   FILE* f = NULL;
   struct json* records = NULL;
   struct json_iterator* iter = NULL;
   bool truncated = true;
   const uint32_t seg_size = 8192;
   const uint32_t blcksz = 8192;
   const uint32_t split_offset = seg_size - 64;
   const uint32_t filler_tot_len = split_offset - SIZE_OF_XLOG_LONG_PHD;
   const uint32_t filler_body_len = filler_tot_len - SIZE_OF_XLOG_RECORD;
   const uint32_t filler_payload_len = filler_body_len - 5;
   const uint32_t split_body_len = 128;
   const uint32_t split_tot_len = SIZE_OF_XLOG_RECORD + split_body_len;
   const uint32_t head_body_len = seg_size - (split_offset + SIZE_OF_XLOG_RECORD);
   const uint32_t tail_body_len = split_body_len - head_body_len;
   const uint32_t rec3_offset = MAXALIGN(SIZE_OF_XLOG_LONG_PHD + tail_body_len);
   const uint32_t rec3_body_len = 16;
   const uint32_t rec3_tot_len = SIZE_OF_XLOG_RECORD + rec3_body_len;
   uint64_t expected_xids[3] = {888, 777, 555};
   int index = 0;

   pgmoneta_test_setup();
   pgmoneta_test_config_save();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   pgmoneta_snprintf(temporary, sizeof(temporary), "%s/walinfo-cross-seg-XXXXXX", pgmoneta_get_tmpdir());
   base_dir = mkdtemp(temporary);
   MCTF_ASSERT_PTR_NONNULL(base_dir, cleanup, "failed to create a temporary WAL archive");
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", base_dir);
   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_NONE;
   if (config->common.number_of_servers < 1)
   {
      config->common.number_of_servers = 1;
   }
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   config->common.servers[0].wal_size = seg_size;
   config->common.servers[0].version = 17;

   wal_dir = pgmoneta_get_server_wal(0);
   MCTF_ASSERT_PTR_NONNULL(wal_dir, cleanup, "wal directory path is null");
   MCTF_ASSERT(pgmoneta_mkdir(wal_dir) == 0, cleanup, "failed to create test wal directory");

   seg1 = calloc(1, seg_size);
   seg2 = calloc(1, seg_size);
   split_logical = calloc(1, split_tot_len);
   MCTF_ASSERT_PTR_NONNULL(seg1, cleanup, "failed to allocate segment 1");
   MCTF_ASSERT_PTR_NONNULL(seg2, cleanup, "failed to allocate segment 2");
   MCTF_ASSERT_PTR_NONNULL(split_logical, cleanup, "failed to allocate split record buffer");

   /* Segment 1 header + filler record + head of cross-segment record */
   struct xlog_long_page_header_data* hdr1 = (struct xlog_long_page_header_data*)seg1;
   hdr1->std.xlp_magic = WAL_MAGIC_V17;
   hdr1->std.xlp_info = XLP_LONG_HEADER;
   hdr1->std.xlp_tli = 1;
   hdr1->std.xlp_pageaddr = seg_size;
   hdr1->std.xlp_rem_len = 0;
   hdr1->xlp_sysid = 1;
   hdr1->xlp_seg_size = seg_size;
   hdr1->xlp_xlog_blcksz = blcksz;

   struct xlog_record* rec1 = (struct xlog_record*)(seg1 + SIZE_OF_XLOG_LONG_PHD);
   rec1->xl_tot_len = filler_tot_len;
   rec1->xl_xid = 555;
   rec1->xl_rmid = RM_XLOG_ID;
   rec1->xl_info = XLOG_NOOP;
   seg1[SIZE_OF_XLOG_LONG_PHD + SIZE_OF_XLOG_RECORD] = (char)XLR_BLOCK_ID_DATA_LONG;
   memcpy(seg1 + SIZE_OF_XLOG_LONG_PHD + SIZE_OF_XLOG_RECORD + 1, &filler_payload_len, sizeof(uint32_t));
   rec1->xl_crc = pgmoneta_wal_store_compute_crc(seg1 + SIZE_OF_XLOG_LONG_PHD, filler_tot_len);

   struct xlog_record* rec2 = (struct xlog_record*)split_logical;
   rec2->xl_tot_len = split_tot_len;
   rec2->xl_xid = 777;
   rec2->xl_prev = seg_size + SIZE_OF_XLOG_LONG_PHD;
   rec2->xl_rmid = RM_XLOG_ID;
   rec2->xl_info = XLOG_NOOP;
   split_logical[SIZE_OF_XLOG_RECORD] = (char)XLR_BLOCK_ID_DATA_SHORT;
   split_logical[SIZE_OF_XLOG_RECORD + 1] = (char)(split_body_len - 2);
   rec2->xl_crc = pgmoneta_wal_store_compute_crc(split_logical, split_tot_len);
   memcpy(seg1 + split_offset, split_logical, SIZE_OF_XLOG_RECORD + head_body_len);

   /* Segment 2 header + continuation of cross-segment record + trailing record */
   struct xlog_long_page_header_data* hdr2 = (struct xlog_long_page_header_data*)seg2;
   hdr2->std.xlp_magic = WAL_MAGIC_V17;
   hdr2->std.xlp_info = XLP_LONG_HEADER | XLP_FIRST_IS_CONTRECORD;
   hdr2->std.xlp_tli = 1;
   hdr2->std.xlp_pageaddr = 2 * seg_size;
   hdr2->std.xlp_rem_len = tail_body_len;
   hdr2->xlp_sysid = 1;
   hdr2->xlp_seg_size = seg_size;
   hdr2->xlp_xlog_blcksz = blcksz;

   memcpy(seg2 + SIZE_OF_XLOG_LONG_PHD, split_logical + SIZE_OF_XLOG_RECORD + head_body_len, tail_body_len);

   struct xlog_record* rec3 = (struct xlog_record*)(seg2 + rec3_offset);
   rec3->xl_tot_len = rec3_tot_len;
   rec3->xl_xid = 888;
   rec3->xl_prev = seg_size + split_offset;
   rec3->xl_rmid = RM_XLOG_ID;
   rec3->xl_info = XLOG_NOOP;
   seg2[rec3_offset + SIZE_OF_XLOG_RECORD] = (char)XLR_BLOCK_ID_DATA_SHORT;
   seg2[rec3_offset + SIZE_OF_XLOG_RECORD + 1] = (char)(rec3_body_len - 2);
   rec3->xl_crc = pgmoneta_wal_store_compute_crc(seg2 + rec3_offset, rec3_tot_len);

   pgmoneta_snprintf(path, sizeof(path), "%s/000000010000000000000001", wal_dir);
   f = fopen(path, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to open segment 1");
   MCTF_ASSERT(fwrite(seg1, seg_size, 1, f) == 1, cleanup, "failed to write segment 1");
   fclose(f);
   f = NULL;

   pgmoneta_snprintf(path, sizeof(path), "%s/000000010000000000000002", wal_dir);
   f = fopen(path, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to open segment 2");
   MCTF_ASSERT(fwrite(seg2, seg_size, 1, f) == 1, cleanup, "failed to write segment 2");
   fclose(f);
   f = NULL;

   /* The archive worker can create the destination before removing the source. */
   pgmoneta_snprintf(path, sizeof(path), "%s/000000010000000000000002.zstd", wal_dir);
   f = fopen(path, "wb");
   MCTF_ASSERT_PTR_NONNULL(f, cleanup, "failed to create the unfinished compressed segment");
   fclose(f);
   f = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_walinfo_scan(0, &records, &truncated), 0,
                      cleanup, "pgmoneta_walinfo_scan failed on cross-segment WAL");
   MCTF_ASSERT(!truncated, cleanup, "small two-segment scan should not be marked truncated");
   MCTF_ASSERT_PTR_NONNULL(records, cleanup, "records array should not be null");
   MCTF_ASSERT_INT_EQ(pgmoneta_json_array_length(records), 3, cleanup, "expected 3 reassembled WAL records");
   MCTF_ASSERT_PTR_NULL(partial_record, cleanup, "partial_record should be cleaned up after scan");

   MCTF_ASSERT_INT_EQ(pgmoneta_json_iterator_create(records, &iter), 0, cleanup, "failed to create records iterator");
   while (pgmoneta_json_iterator_next(iter))
   {
      struct json* entry = (struct json*)pgmoneta_json_get((struct json*)iter->value->data, "Record");
      MCTF_ASSERT_PTR_NONNULL(entry, cleanup, "missing Record object");
      MCTF_ASSERT(!pgmoneta_json_get(entry, "Partial"), cleanup, "cross-segment record should be reassembled, not partial");
      MCTF_ASSERT(index < 3, cleanup, "unexpected extra WAL record");
      MCTF_ASSERT_INT_EQ(pgmoneta_json_get(entry, "Xid"), expected_xids[index], cleanup, "unexpected record order or XID");
      if (index == 1)
      {
         MCTF_ASSERT_INT_EQ(pgmoneta_json_get(entry, "EndLSN"), (uint64_t)(seg_size + split_offset),
                            cleanup, "reassembled cross-segment record should keep its LSN");
      }
      index++;
   }
   MCTF_ASSERT_INT_EQ(index, 3, cleanup, "expected to iterate over 3 records");

cleanup:
   if (f != NULL)
   {
      fclose(f);
   }
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_json_destroy(records);
   free(seg1);
   free(seg2);
   free(split_logical);
   free(wal_dir);
   if (base_dir != NULL)
   {
      pgmoneta_delete_directory(base_dir);
   }
   pgmoneta_test_config_restore();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
write_synthetic_wal_segment(const char* dir, const char* name, uint16_t magic, uint32_t seg_size,
                            uint32_t blcksz, uint64_t pageaddr, uint32_t tot_len)
{
   char path[MAX_PATH];
   FILE* f = NULL;
   char* page = NULL;
   struct xlog_long_page_header_data* long_hdr = NULL;
   struct xlog_record* rec = NULL;

   page = calloc(1, blcksz);
   if (page == NULL)
   {
      return 1;
   }

   long_hdr = (struct xlog_long_page_header_data*)page;
   long_hdr->std.xlp_magic = magic;
   long_hdr->std.xlp_info = XLP_LONG_HEADER;
   long_hdr->std.xlp_tli = 1;
   long_hdr->std.xlp_pageaddr = pageaddr;
   long_hdr->std.xlp_rem_len = 0;
   long_hdr->xlp_sysid = 1;
   long_hdr->xlp_seg_size = seg_size;
   long_hdr->xlp_xlog_blcksz = blcksz;

   if (tot_len > 0)
   {
      rec = (struct xlog_record*)(page + SIZE_OF_XLOG_LONG_PHD);
      rec->xl_tot_len = tot_len;
      rec->xl_rmid = 0;
      rec->xl_info = 0;
   }

   pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir, name);
   f = fopen(path, "wb");
   if (f == NULL)
   {
      free(page);
      return 1;
   }

   if (fwrite(page, blcksz, 1, f) != 1)
   {
      fclose(f);
      free(page);
      return 1;
   }

   fclose(f);
   free(page);
   return 0;
}

MCTF_TEST_NEGATIVE(test_pgmoneta_wal_summary_error_cleans_partial_record)
{
   const char* base_dir = NULL;
   struct main_configuration* config = NULL;
   char* wal_dir = NULL;
   block_ref_table* brt = NULL;
   const uint32_t seg_size = 8192;
   const uint32_t blcksz = 8192;
   uint64_t s_lsn = (uint64_t)seg_size + SIZE_OF_XLOG_LONG_PHD;
   uint64_t e_lsn = (uint64_t)2 * seg_size + 100;

   pgmoneta_test_setup();
   pgmoneta_test_config_save();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_NONE;
   config->common.servers[0].wal_size = seg_size;
   config->common.servers[0].version = 17;

   wal_dir = pgmoneta_append(wal_dir, TEST_BASE_DIR);
   wal_dir = pgmoneta_append(wal_dir, "/wal_summary_err_test");
   pgmoneta_delete_directory(wal_dir);
   MCTF_ASSERT(pgmoneta_mkdir(wal_dir) == 0, cleanup, "failed to create test wal directory");

   /* Segment 1 has a record spanning past EOF so wal_reader populates partial_record */
   MCTF_ASSERT(write_synthetic_wal_segment(wal_dir, "000000010000000000000001", WAL_MAGIC_V17,
                                           seg_size, blcksz, seg_size, blcksz + 64) == 0,
               cleanup, "failed to write first synthetic WAL segment");

   /* Segment 2 has an invalid magic value so summarize_walfile fails */
   MCTF_ASSERT(write_synthetic_wal_segment(wal_dir, "000000010000000000000002", 0xDEAD,
                                           seg_size, blcksz, 2 * seg_size, 0) == 0,
               cleanup, "failed to write second synthetic WAL segment");

   MCTF_ASSERT(pgmoneta_summarize_wal(0, wal_dir, s_lsn, e_lsn, &brt) != 0,
               cleanup, "expected pgmoneta_summarize_wal to fail on invalid second segment");
   MCTF_ASSERT_PTR_NULL(brt, cleanup, "brt should remain NULL on error");
   MCTF_ASSERT_PTR_NULL(partial_record, cleanup, "partial_record should be freed and reset on error");

cleanup:
   if (brt != NULL)
   {
      pgmoneta_brt_destroy(brt);
      brt = NULL;
   }
   if (wal_dir != NULL)
   {
      pgmoneta_delete_directory(wal_dir);
      free(wal_dir);
      wal_dir = NULL;
   }
   pgmoneta_test_config_restore();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_wal_summary_preserves_other_server_version)
{
   const char* base_dir = NULL;
   struct main_configuration* config = NULL;
   struct walfile* wf = NULL;
   char* wal_dir = NULL;
   char* wal_path = NULL;
   block_ref_table* brt = NULL;
   uint64_t s_lsn = (uint64_t)0x1D * RANDOM_SEG_SIZE + SIZE_OF_XLOG_LONG_PHD;
   uint64_t e_lsn = s_lsn + 64;

   pgmoneta_test_setup();
   pgmoneta_test_config_save();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_NONE;
   config->common.number_of_servers = 2;
   config->common.servers[0].version = 16;
   config->common.servers[1].version = 17;
   config->common.servers[1].wal_size = RANDOM_SEG_SIZE;
   pgmoneta_snprintf(config->common.servers[1].name, sizeof(config->common.servers[1].name), "secondary");

   wal_dir = pgmoneta_append(wal_dir, TEST_BASE_DIR);
   wal_dir = pgmoneta_append(wal_dir, "/wal_summary_srv_test");
   pgmoneta_delete_directory(wal_dir);
   MCTF_ASSERT(pgmoneta_mkdir(wal_dir) == 0, cleanup, "failed to create test wal directory");

   wf = pgmoneta_test_generate_check_point_shutdown_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to generate walfile");

   wal_path = pgmoneta_append(wal_path, wal_dir);
   wal_path = pgmoneta_append(wal_path, RANDOM_WALFILE_NAME);
   MCTF_ASSERT(pgmoneta_write_walfile(wf, 1, wal_path) == 0, cleanup, "failed to write walfile");

   MCTF_ASSERT(pgmoneta_summarize_wal(1, wal_dir, s_lsn, e_lsn, &brt) == 0,
               cleanup, "pgmoneta_summarize_wal failed for server 1");
   MCTF_ASSERT_INT_EQ(config->common.servers[0].version, 16,
                      cleanup, "summarizing server 1 must not overwrite server 0 version");

cleanup:
   if (brt != NULL)
   {
      pgmoneta_brt_destroy(brt);
      brt = NULL;
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   free(wal_path);
   if (wal_dir != NULL)
   {
      pgmoneta_delete_directory(wal_dir);
      free(wal_dir);
      wal_dir = NULL;
   }
   pgmoneta_test_config_restore();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_wal_summary_waits_for_delayed_receiver)
{
   const char* base_dir = NULL;
   struct main_configuration* config = NULL;
   struct walfile* wf = NULL;
   char* wal_dir = NULL;
   char* wal_path = NULL;
   block_ref_table* brt = NULL;
   FILE* prealloc = NULL;
   char* zeros = NULL;
   pid_t pid = -1;
   int status = 0;
   uint64_t s_lsn = (uint64_t)0x1D * RANDOM_SEG_SIZE + SIZE_OF_XLOG_LONG_PHD;
   uint64_t e_lsn = s_lsn + 64;

   pgmoneta_test_setup();
   pgmoneta_test_config_save();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   config->running = true;
   config->compression_type = COMPRESSION_NONE;
   config->common.encryption = ENCRYPTION_NONE;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   config->common.servers[0].version = 17;
   config->common.servers[0].wal_size = RANDOM_SEG_SIZE;
   config->common.servers[0].online = true;
   atomic_store(&config->common.servers[0].wal_lsn, 0);

   base_dir = (TEST_BASE_DIR[0] != '\0') ? TEST_BASE_DIR : "/tmp";
   wal_dir = pgmoneta_append(wal_dir, (char*)base_dir);
   wal_dir = pgmoneta_append(wal_dir, "/wal_summary_delayed_rx_test");
   pgmoneta_delete_directory(wal_dir);
   MCTF_ASSERT(pgmoneta_mkdir(wal_dir) == 0, cleanup, "failed to create test wal directory");

   wal_path = pgmoneta_append(wal_path, wal_dir);
   wal_path = pgmoneta_append(wal_path, RANDOM_WALFILE_NAME);
   wal_path = pgmoneta_append(wal_path, ".partial");

   /* Preallocate an all-zero .partial file so file existence alone cannot satisfy summarization */
   zeros = calloc(1, RANDOM_SEG_SIZE);
   MCTF_ASSERT_PTR_NONNULL(zeros, cleanup, "failed to allocate preallocated segment buffer");
   prealloc = fopen(wal_path, "wb");
   MCTF_ASSERT_PTR_NONNULL(prealloc, cleanup, "failed to create preallocated .partial file");
   MCTF_ASSERT(fwrite(zeros, RANDOM_SEG_SIZE, 1, prealloc) == 1, cleanup, "failed to zero-fill preallocated .partial file");
   fclose(prealloc);
   prealloc = NULL;
   free(zeros);
   zeros = NULL;

   wf = pgmoneta_test_generate_check_point_shutdown_v17();
   MCTF_ASSERT_PTR_NONNULL(wf, cleanup, "failed to generate walfile");

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "failed to fork delayed receiver");
   if (pid == 0)
   {
      SLEEP(150000000L);
      if (pgmoneta_write_walfile(wf, 0, wal_path) != 0)
      {
         _exit(1);
      }
      atomic_store(&config->common.servers[0].wal_lsn, (unsigned long long)e_lsn);
      SLEEP(200000000L);
      _exit(0);
   }

   config->common.servers[0].wal_streaming = pid;

   MCTF_ASSERT(pgmoneta_summarize_wal(0, wal_dir, s_lsn, e_lsn, &brt) == 0,
               cleanup, "pgmoneta_summarize_wal failed to wait for delayed WAL receiver");
   MCTF_ASSERT_PTR_NONNULL(brt, cleanup, "brt should not be null after delayed WAL summarization");

   waitpid(pid, &status, 0);
   pid = -1;
   MCTF_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0, cleanup, "delayed receiver child failed");

cleanup:
   if (pid > 0)
   {
      kill(pid, SIGTERM);
      waitpid(pid, NULL, 0);
   }
   if (prealloc != NULL)
   {
      fclose(prealloc);
   }
   free(zeros);
   if (brt != NULL)
   {
      pgmoneta_brt_destroy(brt);
      brt = NULL;
   }
   if (wf != NULL)
   {
      pgmoneta_destroy_walfile(wf);
      wf = NULL;
   }
   free(wal_path);
   if (wal_dir != NULL)
   {
      pgmoneta_delete_directory(wal_dir);
      free(wal_dir);
      wal_dir = NULL;
   }
   pgmoneta_test_config_restore();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_pgmoneta_wal_summary_wait_handles_abort_and_timeout)
{
   struct main_configuration* config = NULL;
   pid_t pid = -1;
   pid_t stop_pid = -1;
   uint64_t target_lsn = (uint64_t)0x1D * RANDOM_SEG_SIZE + SIZE_OF_XLOG_LONG_PHD + 64;

   pgmoneta_test_setup();
   pgmoneta_test_config_save();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration is null");

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "failed to fork stalled receiver");
   if (pid == 0)
   {
      SLEEP(500000000L);
      _exit(0);
   }

   /* Timeout while receiver stalls below target_lsn */
   config->running = true;
   pgmoneta_snprintf(config->common.servers[0].name, sizeof(config->common.servers[0].name), "primary");
   config->common.servers[0].online = true;
   config->common.servers[0].wal_streaming = pid;
   atomic_store(&config->common.servers[0].wal_lsn, 0);
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_summary_wait(0, target_lsn, 100), 1,
                      cleanup, "expected wait to fail on timeout");

   /* Server shutdown requested */
   config->common.servers[0].wal_streaming = pid;
   config->running = false;
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_summary_wait(0, target_lsn, 5000), 1,
                      cleanup, "expected wait to fail on shutdown");

   /* Receiver stops cleanly mid-wait (wal_streaming reset) */
   config->running = true;
   stop_pid = fork();
   MCTF_ASSERT(stop_pid >= 0, cleanup, "failed to fork stopping receiver");
   if (stop_pid == 0)
   {
      SLEEP(50000000L);
      config->common.servers[0].wal_streaming = -1;
      _exit(0);
   }
   config->common.servers[0].wal_streaming = stop_pid;
   MCTF_ASSERT_INT_EQ(pgmoneta_wal_summary_wait(0, target_lsn, 5000), 1,
                      cleanup, "expected wait to fail when WAL streaming stops mid-wait");
   waitpid(stop_pid, NULL, 0);
   stop_pid = -1;

cleanup:
   if (stop_pid > 0)
   {
      kill(stop_pid, SIGTERM);
      waitpid(stop_pid, NULL, 0);
   }
   if (pid > 0)
   {
      kill(pid, SIGTERM);
      waitpid(pid, NULL, 0);
   }
   pgmoneta_test_config_restore();
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_pgmoneta_wal_summary_dbase_drop)
{
   block_ref_table* brt = NULL;
   struct server* saved_server_config = server_config;
   struct server srv = {0};
   struct decoded_xlog_record record = {0};
   unsigned char drop_buf[sizeof(struct xl_dbase_drop_rec) + 2 * sizeof(oid)] = {0};
   struct xl_dbase_drop_rec* drop_rec = (struct xl_dbase_drop_rec*)drop_buf;
   struct xl_dbase_create_wal_log_rec create_rec = {0};
   struct rel_file_locator loc = {0};
   block_number limit = InvalidBlockNumber;

   MCTF_ASSERT_INT_EQ(pgmoneta_brt_create_empty(&brt), 0, cleanup, "failed to create empty BRT");

   record.lsn = 0x1000;
   record.header.xl_rmid = RM_DBASE_ID;
   record.max_block_id = -1;

   /* PostgreSQL 15+: XLOG_DBASE_DROP_V17 must record limit_block=0 for each tablespace */
   srv.version = 17;
   server_config = &srv;
   drop_rec->db_id = 16384;
   drop_rec->ntablespaces = 2;
   drop_rec->tablespace_ids[0] = 1663;
   drop_rec->tablespace_ids[1] = 1664;
   record.header.xl_info = XLOG_DBASE_DROP_V17;
   record.main_data = (char*)drop_buf;
   record.main_data_len = sizeof(drop_buf);

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_record_summary(&record, 0x1000, 0x2000, brt), 0,
                      cleanup, "wal_record_summary failed for XLOG_DBASE_DROP_V17");

   loc.dbOid = 16384;
   loc.relNumber = 0;
   loc.spcOid = 1663;
   limit = InvalidBlockNumber;
   MCTF_ASSERT_PTR_NONNULL(pgmoneta_brt_get_entry(brt, &loc, MAIN_FORKNUM, &limit),
                           cleanup, "missing BRT entry for first tablespace in XLOG_DBASE_DROP_V17");
   MCTF_ASSERT_INT_EQ(limit, 0, cleanup, "expected limit_block=0 for first tablespace");

   loc.spcOid = 1664;
   limit = InvalidBlockNumber;
   MCTF_ASSERT_PTR_NONNULL(pgmoneta_brt_get_entry(brt, &loc, MAIN_FORKNUM, &limit),
                           cleanup, "missing BRT entry for second tablespace in XLOG_DBASE_DROP_V17");
   MCTF_ASSERT_INT_EQ(limit, 0, cleanup, "expected limit_block=0 for second tablespace");

   /* PostgreSQL 15+: XLOG_DBASE_CREATE_WAL_LOG (0x10) must use create_wal_log_rec */
   create_rec.db_id = 16385;
   create_rec.tablespace_id = 1663;
   record.header.xl_info = XLOG_DBASE_CREATE_WAL_LOG;
   record.main_data = (char*)&create_rec;
   record.main_data_len = sizeof(create_rec);

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_record_summary(&record, 0x1000, 0x2000, brt), 0,
                      cleanup, "wal_record_summary failed for XLOG_DBASE_CREATE_WAL_LOG");

   loc.dbOid = 16385;
   loc.spcOid = 1663;
   loc.relNumber = 0;
   limit = InvalidBlockNumber;
   MCTF_ASSERT_PTR_NONNULL(pgmoneta_brt_get_entry(brt, &loc, MAIN_FORKNUM, &limit),
                           cleanup, "missing BRT entry for XLOG_DBASE_CREATE_WAL_LOG");
   MCTF_ASSERT_INT_EQ(limit, 0, cleanup, "expected limit_block=0 for XLOG_DBASE_CREATE_WAL_LOG");

   /* PostgreSQL < 15: XLOG_DBASE_DROP (0x10) must use xl_dbase_drop_rec, not create_wal_log_rec */
   srv.version = 14;
   drop_rec->db_id = 16386;
   drop_rec->ntablespaces = 1;
   drop_rec->tablespace_ids[0] = 1665;
   record.header.xl_info = XLOG_DBASE_DROP;
   record.main_data = (char*)drop_buf;
   record.main_data_len = sizeof(struct xl_dbase_drop_rec) + sizeof(oid);

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_record_summary(&record, 0x1000, 0x2000, brt), 0,
                      cleanup, "wal_record_summary failed for XLOG_DBASE_DROP");

   loc.dbOid = 16386;
   loc.spcOid = 1665;
   loc.relNumber = 0;
   limit = InvalidBlockNumber;
   MCTF_ASSERT_PTR_NONNULL(pgmoneta_brt_get_entry(brt, &loc, MAIN_FORKNUM, &limit),
                           cleanup, "missing BRT entry for XLOG_DBASE_DROP");
   MCTF_ASSERT_INT_EQ(limit, 0, cleanup, "expected limit_block=0 for XLOG_DBASE_DROP");

   loc.spcOid = 1;
   MCTF_ASSERT(pgmoneta_brt_get_entry(brt, &loc, MAIN_FORKNUM, NULL) == NULL,
               cleanup, "XLOG_DBASE_DROP must not misread ntablespaces as spcOid");

cleanup:
   server_config = saved_server_config;
   pgmoneta_brt_destroy(brt);
   MCTF_FINISH();
}

/* Helper functions specific to this test file */
static int
pgmoneta_test_server_info_check(int srv)
{
   return pgmoneta_server_valid(srv) ? 0 : 1;
}

static void
cleanup_connections(SSL** srv_ssl, int* srv_socket, SSL** custom_user_ssl, int* custom_user_socket)
{
   pgmoneta_test_cleanup_connection(srv_ssl, srv_socket);
   pgmoneta_test_cleanup_connection(custom_user_ssl, custom_user_socket);
}
