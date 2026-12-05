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
#include <utils.h>
#include <wal.h>
#include <tscommon.h>
#include <mctf.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SEGSIZE (16 * 1024 * 1024)

static int make_dir(char* dir, size_t size);
static int make_files(char* dir, const char** names);

MCTF_TEST(test_wal_streaming_start_ignores_non_segments)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 99;
   uint32_t high = 99;
   uint32_t low = 99;
   const char* names[] = {
      "000000010000000000000003",
      "000000010000000000000004.partial",
      "walbridge.lsnmap",
      "walbridge.lsnmap.feedback",
      "walbridge.lsnmap.zstd.aes",
      "00000001.history",
      "backup_label",
      "000000010000000000000005.zstd.tmp",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "find streaming start failed");
   MCTF_ASSERT_INT_EQ(tli, 1, cleanup, "timeline");
   MCTF_ASSERT_INT_EQ(high, 0, cleanup, "xlogid");
   MCTF_ASSERT_INT_EQ(low, 4 * SEGSIZE, cleanup, "must resume in the open .partial segment");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_streaming_start_empty)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 99;
   uint32_t high = 99;
   uint32_t low = 99;
   const char* names[] = {
      "walbridge.lsnmap",
      "00000001.history",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "find streaming start failed");
   MCTF_ASSERT_INT_EQ(tli, 0, cleanup, "no segment must report timeline 0");
   MCTF_ASSERT_INT_EQ(high, 0, cleanup, "xlogid");
   MCTF_ASSERT_INT_EQ(low, 0, cleanup, "offset");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_streaming_start_compressed_encrypted)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000010000000000000002.gz",
      "000000010000000000000003.zstd.aes",
      "000000010000000000000004.lz4.aes",
      "000000010000000000000005.aes",
      "000000010000000000000006.bz2",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "find streaming start failed");
   MCTF_ASSERT_INT_EQ(tli, 1, cleanup, "timeline");
   MCTF_ASSERT_INT_EQ(high, 0, cleanup, "xlogid");
   MCTF_ASSERT_INT_EQ(low, 7 * SEGSIZE, cleanup, "must start after the last sealed segment");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_streaming_start_sealed_beats_partial)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000010000000000000007.partial",
      "000000010000000000000007.zstd",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "find streaming start failed");
   MCTF_ASSERT_INT_EQ(low, 8 * SEGSIZE, cleanup, "sealed segment must win over its .partial");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_wal_streaming_start_timeline_and_rollover)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000010000000300000009",
      "0000000200000000000000FF",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "find streaming start failed");
   MCTF_ASSERT_INT_EQ(tli, 2, cleanup, "greatest timeline must win");
   MCTF_ASSERT_INT_EQ(high, 1, cleanup, "must roll over to the next xlogid");
   MCTF_ASSERT_INT_EQ(low, 0, cleanup, "offset");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

/* the WAL directory is shared with the main daemon: never stop on a stray file */
MCTF_TEST(test_wal_streaming_start_unknown_suffix)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000010000000000000003",
      "000000010000000000000009.bak",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 0,
                      cleanup, "unknown suffix must be skipped");
   MCTF_ASSERT_INT_EQ(tli, 1, cleanup, "timeline");
   MCTF_ASSERT_INT_EQ(low, 4 * SEGSIZE, cleanup, "the .bak file must not decide the start");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST_NEGATIVE(test_wal_streaming_start_timeline_zero)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000000000000000000003",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 1,
                      cleanup, "timeline 0 must fail");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

/* 16 MB segments give 256 segments per xlogid */
MCTF_TEST_NEGATIVE(test_wal_streaming_start_invalid_segment)
{
   char dir[MAX_PATH] = {0};
   uint32_t tli = 0;
   uint32_t high = 0;
   uint32_t low = 0;
   const char* names[] = {
      "000000010000000000000100",
      NULL,
   };

   pgmoneta_test_setup();

   MCTF_ASSERT_INT_EQ(make_dir(dir, sizeof(dir)), 0, cleanup, "mkdtemp failed");
   MCTF_ASSERT_INT_EQ(make_files(dir, names), 0, cleanup, "create files failed");

   MCTF_ASSERT_INT_EQ(pgmoneta_wal_find_streaming_start(dir, SEGSIZE, &tli, &high, &low), 1,
                      cleanup, "segment number out of range must fail");

cleanup:
   if (dir[0] != '\0')
   {
      pgmoneta_delete_directory(dir);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

static int
make_dir(char* dir, size_t size)
{
   pgmoneta_snprintf(dir, size, "%s", "/tmp/pgmoneta_wal_start_XXXXXX");
   if (mkdtemp(dir) == NULL)
   {
      dir[0] = '\0';
      return 1;
   }
   return 0;
}

static int
make_files(char* dir, const char** names)
{
   char path[MAX_PATH];
   FILE* f = NULL;

   for (int i = 0; names[i] != NULL; i++)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
      f = fopen(path, "w");
      if (f == NULL)
      {
         return 1;
      }
      fclose(f);
   }
   return 0;
}
