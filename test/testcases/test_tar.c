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
#include <tar.h>
#include <mctf.h>
#include <tscommon.h>
#include <utils.h>

#include <archive.h>
#include <archive_entry.h>
#include <sys/stat.h>
#include <unistd.h>

static int check_extraction_paths(bool reject_unsafe);
static int write_archive(char* path, char* name, char* link, bool hard, int compression);

static int
write_archive(char* path, char* name, char* link, bool hard, int compression)
{
   struct archive* archive = archive_write_new();
   struct archive_entry* entry = archive_entry_new();
   int status = ARCHIVE_OK;
   int result = 1;
   bool directory = pgmoneta_ends_with(name, "/");

   if (archive == NULL || entry == NULL)
   {
      goto done;
   }
   archive_write_set_format_pax_restricted(archive);
   if (compression == COMPRESSION_CLIENT_LZ4)
   {
      status = archive_write_add_filter_lz4(archive);
      if (status != ARCHIVE_OK && status != ARCHIVE_WARN)
      {
         goto done;
      }
   }
   if (compression == COMPRESSION_CLIENT_ZSTD)
   {
      status = archive_write_add_filter_zstd(archive);
      if (status != ARCHIVE_OK && status != ARCHIVE_WARN)
      {
         goto done;
      }
   }
   if (archive_write_open_filename(archive, path) != ARCHIVE_OK)
   {
      goto done;
   }
   if (link != NULL && !hard)
   {
      archive_entry_set_pathname(entry, "link-target");
      archive_entry_set_perm(entry, 0600);
      archive_entry_set_filetype(entry, AE_IFREG);
      archive_entry_set_size(entry, 4);
      if (archive_write_header(archive, entry) != ARCHIVE_OK || archive_write_data(archive, "data", 4) != 4)
      {
         goto done;
      }
      archive_entry_clear(entry);
   }
   archive_entry_set_pathname(entry, name);
   archive_entry_set_perm(entry, 0600);
   archive_entry_set_filetype(entry, link != NULL && !hard ? AE_IFLNK : AE_IFREG);
   if (directory)
   {
      archive_entry_set_filetype(entry, AE_IFDIR);
      archive_entry_set_perm(entry, 0700);
      archive_entry_set_size(entry, 0);
   }
   else if (link != NULL)
   {
      if (hard)
      {
         archive_entry_set_hardlink(entry, link);
      }
      else
      {
         archive_entry_set_symlink(entry, link);
      }
   }
   else
   {
      archive_entry_set_size(entry, 4);
   }
   if (archive_write_header(archive, entry) != ARCHIVE_OK)
   {
      goto done;
   }
   if (link == NULL && !directory && archive_write_data(archive, "data", 4) != 4)
   {
      goto done;
   }
   result = archive_write_close(archive) == ARCHIVE_OK ? 0 : 1;
done:
   archive_entry_free(entry);
   archive_write_free(archive);
   return result;
}

MCTF_TEST_NEGATIVE(test_tar_import_limits)
{
   char root[MAX_PATH];
   char archive[MAX_PATH];
   char destination[MAX_PATH];
   char path[MAX_PATH];
   struct tar_options options = {0};
   bool created = false;

   pgmoneta_test_setup();
   snprintf(root, sizeof(root), "%s/tar_limits_XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(root), cleanup, "temporary directory failed");
   created = true;
   snprintf(archive, sizeof(archive), "%s/input.tar", root);
   snprintf(destination, sizeof(destination), "%s/destination", root);
   snprintf(path, sizeof(path), "%s/file", destination);
   MCTF_ASSERT_INT_EQ(mkdir(destination, 0700), 0, cleanup, "destination mkdir failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&options.files), 0, cleanup, "file map failed");
   options.limit = 0;
   MCTF_ASSERT_INT_EQ(write_archive(archive, "empty-directory/", NULL, false, COMPRESSION_NONE), 0, cleanup,
                      "directory-only archive creation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 0, cleanup,
                      "directory-only partition rejected");
   MCTF_ASSERT_INT_EQ(options.extracted_size, 0, cleanup, "directory-only partition changed the byte count");
   options.limit = 3;
   MCTF_ASSERT_INT_EQ(write_archive(archive, "/file", NULL, false, COMPRESSION_NONE), 0, cleanup, "archive creation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 1, cleanup, "oversize archive accepted");
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "oversize file written");
   options.limit = 4;
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 0, cleanup, "bounded extraction failed");
   MCTF_ASSERT_INT_EQ(options.extracted_size, 4, cleanup, "wrong extracted size");
   options.limit = 8;
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 1, cleanup, "duplicate file accepted");
   MCTF_ASSERT_INT_EQ(write_archive(archive, "../outside", NULL, false, COMPRESSION_NONE), 0, cleanup, "traversal fixture failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 1, cleanup, "traversal accepted in import");
   MCTF_ASSERT_INT_EQ(write_archive(archive, "link", "link-target", false, COMPRESSION_NONE), 0, cleanup, "symlink archive failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 1, cleanup, "link accepted in import");
   snprintf(path, sizeof(path), "%s/link-target", destination);
   MCTF_ASSERT(!pgmoneta_exists(path), cleanup, "mixed partition was partially extracted");
cleanup:
   pgmoneta_art_destroy(options.files);
   if (created)
   {
      pgmoneta_delete_directory(root);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_tar_compressed_import)
{
   char root[MAX_PATH];
   char archive[MAX_PATH];
   char destination[MAX_PATH];
   struct tar_options options = {0};
   bool created = false;
   int compression[] = {COMPRESSION_CLIENT_LZ4, COMPRESSION_CLIENT_ZSTD};
   char* names[] = {"lz4-file", "zstd-file"};

   pgmoneta_test_setup();
   snprintf(root, sizeof(root), "%s/tar_compressed_XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(root), cleanup, "temporary directory failed");
   created = true;
   snprintf(archive, sizeof(archive), "%s/input.tar", root);
   snprintf(destination, sizeof(destination), "%s/destination", root);
   MCTF_ASSERT_INT_EQ(mkdir(destination, 0700), 0, cleanup, "destination mkdir failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_art_create(&options.files), 0, cleanup, "file map failed");
   options.limit = 8;
   for (size_t i = 0; i < 2; i++)
   {
      options.compression = compression[i];
      MCTF_ASSERT_INT_EQ(write_archive(archive, names[i], NULL, false, compression[i]), 0, cleanup, "compressed archive creation failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, &options), 0, cleanup, "compressed extraction failed");
      MCTF_ASSERT(pgmoneta_art_contains_key(options.files, names[i]), cleanup, "compressed file missing");
   }
   MCTF_ASSERT_INT_EQ(options.extracted_size, 8, cleanup, "wrong cumulative size");
cleanup:
   pgmoneta_art_destroy(options.files);
   if (created)
   {
      pgmoneta_delete_directory(root);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_tar_extraction_paths)
{
   return check_extraction_paths(false);
}

MCTF_TEST_NEGATIVE(test_tar_rejects_unsafe_paths)
{
   return check_extraction_paths(true);
}

static int
check_extraction_paths(bool reject_unsafe)
{
   char root[MAX_PATH];
   char archive[MAX_PATH];
   char destination[MAX_PATH];
   char outside[MAX_PATH];
   char path[MAX_PATH];
   struct stat st;
   FILE* file = NULL;
   bool created = false;

   pgmoneta_test_setup();
   snprintf(root, sizeof(root), "%s/tar_paths_XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(root), cleanup, "temporary directory failed");
   created = true;
   snprintf(archive, sizeof(archive), "%s/input.tar", root);
   snprintf(destination, sizeof(destination), "%s/destination", root);
   snprintf(outside, sizeof(outside), "%s/outside", root);
   MCTF_ASSERT_INT_EQ(write_archive(archive, "file", NULL, false, COMPRESSION_NONE), 0, cleanup, "archive creation failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, NULL), 0, cleanup, "normal extraction failed");
   snprintf(path, sizeof(path), "%s/file", destination);
   MCTF_ASSERT_INT_EQ(stat(path, &st), 0, cleanup, "extracted file missing");
   MCTF_ASSERT_INT_EQ(st.st_size, 4, cleanup, "extracted file size changed");
   if (reject_unsafe)
   {
      MCTF_ASSERT_INT_EQ(write_archive(archive, "../outside", NULL, false, COMPRESSION_NONE), 0, cleanup, "traversal archive failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, NULL), 1, cleanup, "traversal accepted");
      MCTF_ASSERT(!pgmoneta_exists(outside), cleanup, "wrote outside destination");
      file = fopen(outside, "w");
      MCTF_ASSERT_PTR_NONNULL(file, cleanup, "outside fixture failed");
      fputs("unchanged", file);
      fclose(file);
      file = NULL;
      MCTF_ASSERT_INT_EQ(write_archive(archive, "escape", "../outside", true, COMPRESSION_NONE), 0, cleanup, "hardlink traversal fixture failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, NULL), 1, cleanup, "hardlink traversal accepted");
      snprintf(path, sizeof(path), "%s/pivot", destination);
      MCTF_ASSERT_INT_EQ(symlink(root, path), 0, cleanup, "symlink fixture failed");
      MCTF_ASSERT_INT_EQ(write_archive(archive, "pivot/outside", NULL, false, COMPRESSION_NONE), 0, cleanup, "symlink traversal fixture failed");
      MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, NULL), 1, cleanup, "symlink traversal accepted");
      MCTF_ASSERT_INT_EQ(stat(outside, &st), 0, cleanup, "outside file missing");
      MCTF_ASSERT_INT_EQ(st.st_size, 9, cleanup, "outside file modified");
   }
   MCTF_ASSERT_INT_EQ(write_archive(archive, "hard", "file", true, COMPRESSION_NONE), 0, cleanup, "hardlink archive failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_untar(archive, destination, NULL), 0, cleanup, "internal hardlink failed");
cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   if (created)
   {
      pgmoneta_delete_directory(root);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
