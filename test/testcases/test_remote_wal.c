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

#include <pgmoneta.h>
#include <mctf.h>
#include <shmem.h>
#include <storage.h>
#include <tscommon.h>
#include <utils.h>
#include <workflow.h>

#include <string.h>

MCTF_TEST(test_remote_wal_segment_is_older)
{
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older(NULL, "000000010000000000000003"), cleanup,
               "NULL object name should not match");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("primary/wal/00000002.history", "000000010000000000000003"), cleanup,
               "history files must never be deleted");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("primary/wal/README.txt", "000000010000000000000003"), cleanup,
               "non-WAL file name should not match");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("primary/wal/0.txt", "000000010000000000000003"), cleanup,
               "short hex-prefixed non-WAL file name should not match");

   MCTF_ASSERT(pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000001", NULL), cleanup,
               "completed WAL segment should be deleted when srv_wal is NULL");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000001.partial", NULL), cleanup,
               "partial WAL segment must be kept when srv_wal is NULL");

   MCTF_ASSERT(pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000002",
                                             "000000010000000000000003"),
               cleanup, "older WAL segment should be deleted");
   MCTF_ASSERT(pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000002.partial",
                                             "000000010000000000000003.zstd"),
               cleanup, "older partial segment should be deleted before compressed oldest backup WAL");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000003",
                                              "000000010000000000000003.zstd"),
               cleanup, "equal WAL segment must not be deleted when srv_wal has compression suffix");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000003.partial",
                                              "000000010000000000000003"),
               cleanup, "equal partial WAL segment must not be deleted");
   MCTF_ASSERT(!pgmoneta_wal_segment_is_older("pgmoneta/primary/wal/000000010000000000000004",
                                              "000000010000000000000003.zstd.aes"),
               cleanup, "newer WAL segment must be kept");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_remote_wal_workflow_factories)
{
   struct workflow* s3_wf = NULL;
   struct workflow* azure_wf = NULL;
   struct workflow* invalid_wf = NULL;

   s3_wf = pgmoneta_storage_create_s3(WORKFLOW_TYPE_WAL_SHIPPING);
   MCTF_ASSERT_PTR_NONNULL(s3_wf, cleanup, "S3 WAL shipping workflow creation failed");
   MCTF_ASSERT_PTR_NONNULL(s3_wf->name, cleanup, "S3 WAL workflow missing name");
   MCTF_ASSERT_PTR_NONNULL(s3_wf->setup, cleanup, "S3 WAL workflow missing setup");
   MCTF_ASSERT_PTR_NONNULL(s3_wf->execute, cleanup, "S3 WAL workflow missing execute");
   MCTF_ASSERT_PTR_NONNULL(s3_wf->teardown, cleanup, "S3 WAL workflow missing teardown");

   azure_wf = pgmoneta_storage_create_azure(WORKFLOW_TYPE_WAL_SHIPPING);
   MCTF_ASSERT_PTR_NONNULL(azure_wf, cleanup, "Azure WAL shipping workflow creation failed");
   MCTF_ASSERT_PTR_NONNULL(azure_wf->name, cleanup, "Azure WAL workflow missing name");
   MCTF_ASSERT_PTR_NONNULL(azure_wf->setup, cleanup, "Azure WAL workflow missing setup");
   MCTF_ASSERT_PTR_NONNULL(azure_wf->execute, cleanup, "Azure WAL workflow missing execute");
   MCTF_ASSERT_PTR_NONNULL(azure_wf->teardown, cleanup, "Azure WAL workflow missing teardown");

   invalid_wf = pgmoneta_storage_create_s3(9999);
   MCTF_ASSERT_PTR_NULL(invalid_wf, cleanup, "S3 invalid workflow type should return NULL");

   invalid_wf = pgmoneta_storage_create_azure(9999);
   MCTF_ASSERT_PTR_NULL(invalid_wf, cleanup, "Azure invalid workflow type should return NULL");

cleanup:
   pgmoneta_workflow_destroy(s3_wf);
   pgmoneta_workflow_destroy(azure_wf);
   MCTF_FINISH();
}

MCTF_TEST(test_remote_wal_ship_invalid_args)
{
   MCTF_ASSERT_INT_EQ(pgmoneta_s3_wal_ship(PRIMARY_SERVER, NULL, "000000010000000000000001", false), 1,
                      cleanup, "S3 wal_ship should reject NULL wal_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_s3_wal_ship(PRIMARY_SERVER, "/tmp", NULL, false), 1,
                      cleanup, "S3 wal_ship should reject NULL filename");
   MCTF_ASSERT_INT_EQ(pgmoneta_s3_wal_ship(PRIMARY_SERVER, "/tmp", "", false), 1,
                      cleanup, "S3 wal_ship should reject empty filename");
   MCTF_ASSERT_INT_EQ(pgmoneta_s3_wal_delete_partial(PRIMARY_SERVER, NULL), 1,
                      cleanup, "S3 wal_delete_partial should reject NULL filename");

   MCTF_ASSERT_INT_EQ(pgmoneta_azure_wal_ship(PRIMARY_SERVER, NULL, "000000010000000000000001", false), 1,
                      cleanup, "Azure wal_ship should reject NULL wal_dir");
   MCTF_ASSERT_INT_EQ(pgmoneta_azure_wal_ship(PRIMARY_SERVER, "/tmp", NULL, false), 1,
                      cleanup, "Azure wal_ship should reject NULL filename");
   MCTF_ASSERT_INT_EQ(pgmoneta_azure_wal_ship(PRIMARY_SERVER, "/tmp", "", false), 1,
                      cleanup, "Azure wal_ship should reject empty filename");
   MCTF_ASSERT_INT_EQ(pgmoneta_azure_wal_delete_partial(PRIMARY_SERVER, NULL), 1,
                      cleanup, "Azure wal_delete_partial should reject NULL filename");

cleanup:
   MCTF_FINISH();
}
