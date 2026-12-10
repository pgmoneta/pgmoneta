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
#include <tscommon.h>
#include <mctf.h>
#include <utils.h>
#include <vfile.h>

#include <stdio.h>

MCTF_TEST(test_vfile_local)
{
   char* dir = NULL;
   char* tmp_file = NULL;
   char* sample_file = NULL;
   struct vfile* reader = NULL;
   struct vfile* writer = NULL;
   char buf[128] = {0};
   size_t s = 0;
   bool last_chunk = false;
   dir = pgmoneta_append(dir, TEST_BASE_DIR);
   dir = pgmoneta_append(dir, "/vfile_local");

   sample_file = pgmoneta_append(sample_file, TEST_BASE_DIR);
   sample_file = pgmoneta_append(sample_file, "/resource/vfile_test/text.txt");

   tmp_file = pgmoneta_append(tmp_file, dir);
   tmp_file = pgmoneta_append(tmp_file, "/tmp_text.txt");

   pgmoneta_mkdir(dir);

   MCTF_ASSERT(!pgmoneta_vfile_create_local(sample_file, "r", &reader), cleanup);
   MCTF_ASSERT(!pgmoneta_vfile_create_local(tmp_file, "w", &writer), cleanup);
   MCTF_ASSERT(!reader->read(reader, buf, sizeof(buf), &s, &last_chunk), cleanup);
   MCTF_ASSERT(last_chunk, cleanup);
   MCTF_ASSERT(!writer->write(writer, buf, s, last_chunk), cleanup);

   //close writer to flush the file
   pgmoneta_vfile_destroy(writer);
   writer = NULL;

   MCTF_ASSERT(pgmoneta_compare_files(sample_file, tmp_file), cleanup);

cleanup:
   pgmoneta_delete_directory(dir);
   pgmoneta_vfile_destroy(reader);
   pgmoneta_vfile_destroy(writer);
   free(dir);
   free(tmp_file);
   free(sample_file);
   MCTF_FINISH();
}

MCTF_TEST(test_vfile_local_edge_cases)
{
   char* dir = NULL;
   char* tmp_file = NULL;
   struct vfile* vf = NULL;
   char buf[16];
   size_t s = 0;
   bool last_chunk = false;

   dir = pgmoneta_append(dir, TEST_BASE_DIR);
   dir = pgmoneta_append(dir, "/vfile_local_edge");
   tmp_file = pgmoneta_append(tmp_file, dir);
   tmp_file = pgmoneta_append(tmp_file, "/tmp.txt");

   pgmoneta_mkdir(dir);

   // NULL argument checks in pgmoneta_vfile_create_local
   MCTF_ASSERT(pgmoneta_vfile_create_local(tmp_file, "w", NULL) != 0, cleanup, "create_local with NULL vfile should fail");
   MCTF_ASSERT(pgmoneta_vfile_create_local(NULL, "w", &vf) != 0, cleanup, "create_local with NULL path should fail");
   MCTF_ASSERT_PTR_NULL(vf, cleanup, "vf should remain NULL on failure");
   MCTF_ASSERT(pgmoneta_vfile_create_local(tmp_file, NULL, &vf) != 0, cleanup, "create_local with NULL mode should fail");
   MCTF_ASSERT_PTR_NULL(vf, cleanup, "vf should remain NULL on failure");

   // Open and exercise NULL buffer/output guards on read/write
   MCTF_ASSERT(!pgmoneta_vfile_create_local(tmp_file, "w+", &vf), cleanup);
   MCTF_ASSERT(vf->write(vf, NULL, 4, false) != 0, cleanup, "write with NULL buffer should fail");
   MCTF_ASSERT(vf->write(vf, "test", 4, true) == 0, cleanup, "write should succeed");
   MCTF_ASSERT(vf->read(vf, buf, sizeof(buf), NULL, &last_chunk) != 0, cleanup, "read with NULL size should fail");
   MCTF_ASSERT(vf->read(vf, buf, sizeof(buf), &s, NULL) != 0, cleanup, "read with NULL last_chunk should fail");
   MCTF_ASSERT(vf->read(vf, NULL, sizeof(buf), &s, &last_chunk) != 0, cleanup, "read with NULL buffer should fail");

   // Close before delete: delete must not call fclose(NULL)
   MCTF_ASSERT(vf->close(vf) == 0, cleanup, "close should succeed");
   MCTF_ASSERT(vf->delete(vf) == 0, cleanup, "delete after close should succeed");

cleanup:
   pgmoneta_vfile_destroy(vf);
   pgmoneta_delete_directory(dir);
   free(tmp_file);
   free(dir);
   MCTF_FINISH();
}