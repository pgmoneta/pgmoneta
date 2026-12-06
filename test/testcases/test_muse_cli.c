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

#include <mctf.h>
#include <tscommon.h>
#include <utils.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

MCTF_TEST_NEGATIVE(test_muse_missing_ending_backup)
{
   char root[] = "/tmp/pgmoneta-muse-XXXXXX";
   char* directory = mkdtemp(root);
   char source[MAX_PATH];
   char wal[MAX_PATH];
   char destination[MAX_PATH];
   char workspace[MAX_PATH];
   char config[MAX_PATH];
   char binary[MAX_PATH];
   char command[3 * MAX_PATH];
   char* output = NULL;
   FILE* file;
   int written;
   int status;
   int exit_code = 0;

   MCTF_ASSERT_PTR_NONNULL(directory, cleanup, "Could not create the fixture directory");
   pgmoneta_snprintf(source, sizeof(source), "%s/source", directory);
   pgmoneta_snprintf(wal, sizeof(wal), "%s/wal", directory);
   pgmoneta_snprintf(destination, sizeof(destination), "%s/destination", directory);
   pgmoneta_snprintf(workspace, sizeof(workspace), "%s/workspace", directory);
   pgmoneta_snprintf(config, sizeof(config), "%s/pgmoneta.conf", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(source), 0, cleanup, "Could not create the source directory");
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(wal), 0, cleanup, "Could not create the WAL directory");

   file = fopen(config, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "Could not open the configuration file");
   written = fprintf(file, "[pgmoneta]\nbase_dir = %s\nworkspace = %s\n"
                           "[muse]\nsource_tool = pgbackrest\nsource_data_dir = %s\nsource_wal_dir = %s\n",
                     destination, workspace, source, wal);
   status = fclose(file);
   MCTF_ASSERT(written > 0 && status == 0, cleanup, "Could not write the configuration");
   MCTF_ASSERT_INT_EQ(pgmoneta_test_resolve_binary_path("pgmoneta-muse", binary), 0, cleanup,
                      "Could not locate pgmoneta-muse");
   pgmoneta_snprintf(command, sizeof(command), "\"%s\" -c \"%s\" -s primary -b 20260101-000000F", binary, config);
   MCTF_ASSERT_INT_EQ(pgmoneta_test_exec_command(command, &output, &exit_code), 0, cleanup,
                      "Could not run pgmoneta-muse");
   MCTF_ASSERT(exit_code != 0, cleanup, "Migration of a missing backup succeeded");
   MCTF_ASSERT(strstr(output, "Unable to find backup 20260101-000000F") != NULL, cleanup,
               "Expected a diagnostic identifying the missing backup, got: %s", output);
   MCTF_ASSERT(!pgmoneta_exists(workspace), cleanup, "Migration created a workspace");
   MCTF_ASSERT(!pgmoneta_exists(destination), cleanup, "Migration created a destination");

cleanup:
   free(output);
   if (directory != NULL)
   {
      pgmoneta_delete_directory(directory);
   }
   MCTF_FINISH();
}
