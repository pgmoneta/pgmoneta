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
#include <info.h>
#include <mctf.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int
write_info_file(char* path, int tablespaces)
{
   FILE* f = fopen(path, "w");
   char longvalue[300];

   if (f == NULL)
   {
      return 1;
   }

   memset(longvalue, 'p', sizeof(longvalue));
   longvalue[sizeof(longvalue) - 1] = '\0';

   fprintf(f, "LABEL=20260101000000\n");
   fprintf(f, "TYPE=1\n");
   fprintf(f, "PARENT_LABEL=%s\n", longvalue);
   fprintf(f, "TABLESPACES=%d\n", tablespaces);
   for (int i = 0; i < tablespaces; i++)
   {
      fprintf(f, "TABLESPACE%d=ts%d\n", i, i);
      fprintf(f, "TABLESPACE_OID%d=%d\n", i, 16400 + i);
      fprintf(f, "TABLESPACE_PATH%d=/tmp/ts%d\n", i, i);
   }
   fprintf(f, "COMMENTS=ok\n");

   return fclose(f);
}

/*
 * backup.info is read back for every backup in an incremental chain, so a value
 * longer than its field, or more tablespaces than there is room for, must be
 * clamped rather than written past the struct fields.
 */
MCTF_TEST(test_info_load_clamps_oversized_values)
{
   char path[MAX_PATH];
   struct backup* bck = NULL;

   memset(path, 0, sizeof(path));
   snprintf(path, sizeof(path), "/tmp/pgmoneta-info-%d.info", (int)getpid());

   MCTF_ASSERT(write_info_file(path, 70) == 0, cleanup, "could not write backup.info");
   MCTF_ASSERT(pgmoneta_load_info_file(path, &bck) == 0, cleanup, "load of backup.info failed");
   MCTF_ASSERT_PTR_NONNULL(bck, cleanup, "backup null");

   MCTF_ASSERT(strlen(bck->parent_label) == sizeof(bck->parent_label) - 1, cleanup,
               "parent label is not clamped to its field");
   MCTF_ASSERT(strcmp(bck->label, "20260101000000") == 0, cleanup, "label damaged by oversized parent label");
   MCTF_ASSERT(strcmp(bck->comments, "ok") == 0, cleanup, "comments damaged by oversized parent label");
   MCTF_ASSERT(bck->number_of_tablespaces == MAX_NUMBER_OF_TABLESPACES, cleanup,
               "tablespace count is not clamped");
   MCTF_ASSERT(strcmp(bck->tablespaces[MAX_NUMBER_OF_TABLESPACES - 1], "ts63") == 0, cleanup,
               "last tablespace not read");

cleanup:
   free(bck);
   unlink(path);

   MCTF_FINISH();
}

/*
 * EXTRA is written after COMMENTS, so loading it into the wrong field loses the
 * comments, and the extra directory is lost on the next save. Values may
 * contain '='.
 */
MCTF_TEST(test_info_comments_and_extra_survive_reload)
{
   char dir[] = "/tmp/pgmoneta_test_info_XXXXXX";
   char root[MAX_PATH];
   char path[MAX_PATH];
   struct backup* bck = NULL;
   struct backup* loaded = NULL;
   bool created = false;

   memset(root, 0, sizeof(root));
   memset(path, 0, sizeof(path));

   MCTF_ASSERT_PTR_NONNULL(mkdtemp(dir), cleanup, "mkdtemp failed");
   created = true;

   bck = (struct backup*)calloc(1, sizeof(struct backup));
   MCTF_ASSERT_PTR_NONNULL(bck, cleanup, "calloc failed");
   pgmoneta_snprintf(bck->label, sizeof(bck->label), "%s", "20260101000000");
   pgmoneta_snprintf(bck->comments, sizeof(bck->comments), "%s", "owner|a=b");
   pgmoneta_snprintf(bck->extra, sizeof(bck->extra), "%s", "/data/x=y");

   pgmoneta_snprintf(root, sizeof(root), "%s/", dir);
   pgmoneta_snprintf(path, sizeof(path), "%s%s", root, bck->label);
   MCTF_ASSERT(mkdir(path, S_IRWXU) == 0, cleanup, "mkdir failed");

   MCTF_ASSERT(pgmoneta_save_info(root, bck) == 0, cleanup, "save of backup.info failed");

   pgmoneta_snprintf(path, sizeof(path), "%s%s/backup.info", root, bck->label);
   MCTF_ASSERT(pgmoneta_load_info_file(path, &loaded) == 0, cleanup, "load of backup.info failed");
   MCTF_ASSERT_PTR_NONNULL(loaded, cleanup, "backup null");

   MCTF_ASSERT(strcmp(loaded->comments, "owner|a=b") == 0, cleanup, "comments not loaded intact");
   MCTF_ASSERT(strcmp(loaded->extra, "/data/x=y") == 0, cleanup, "extra not loaded intact");

cleanup:
   if (created)
   {
      unlink(path);
      pgmoneta_snprintf(path, sizeof(path), "%s/20260101000000", dir);
      rmdir(path);
      rmdir(dir);
   }
   free(loaded);
   free(bck);

   MCTF_FINISH();
}
