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

/* pgmoneta */
#include <logging.h>
#include <pgmoneta.h>
#include <tar.h>
#include <utils.h>

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int configure_import_filter(struct archive* a, int compression, char* path);
static int write_tar_directory(struct archive* a, char* src);
static int write_tar_file(struct archive* a, char* src, char* dst);

int
pgmoneta_tar(struct deque* directories, char* dst)
{
   struct archive* a = NULL;
   struct deque_iterator* iter = NULL;
   int status;

   if (pgmoneta_deque_empty(directories) || dst == NULL)
   {
      goto error;
   }

   a = archive_write_new();
   if (a == NULL)
   {
      goto error;
   }

   archive_write_set_format_ustar(a);
   status = archive_write_open_filename(a, dst);

   if (status != ARCHIVE_OK)
   {
      pgmoneta_log_error("Could not create tar file %s", dst);
      goto error;
   }

   pgmoneta_deque_iterator_create(directories, &iter);
   while (pgmoneta_deque_iterator_next(iter))
   {
      if (write_tar_directory(a, (char*)pgmoneta_value_data(iter->value)))
      {
         goto error;
      }
   }
   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   if (archive_write_close(a) != ARCHIVE_OK)
   {
      pgmoneta_log_error("Could not write tar file %s: %s", dst, archive_error_string(a));
      goto error;
   }
   archive_write_free(a);

   return 0;

error:
   pgmoneta_deque_iterator_destroy(iter);

   if (a != NULL)
   {
      archive_write_close(a);
      archive_write_free(a);

      if (pgmoneta_exists(dst))
      {
         pgmoneta_delete_file(dst, NULL);
      }
   }

   return 1;
}

int
pgmoneta_untar(char* src, char* dst, struct tar_options* options)
{
   struct archive* a = NULL;
   struct archive_entry* entry = NULL;
   la_int64_t entry_size = 0;
   uint64_t extracted_size = 0;
   unsigned long free_space = 0;
   char dst_file_path[MAX_PATH];
   char link_path[MAX_PATH];
   char* destination = NULL;
   const char* entry_path = NULL;
   const char* link = NULL;
   int status;
   int length;
   int flags = ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS;

   if (src == NULL || dst == NULL)
   {
      goto error;
   }

   if (!pgmoneta_exists(dst) && pgmoneta_mkdir(dst))
   {
      pgmoneta_log_error("Failed to create TAR destination: %s", dst);
      goto error;
   }
   destination = realpath(dst, NULL);
   if (destination == NULL)
   {
      pgmoneta_log_error("Failed to resolve TAR destination: %s", dst);
      goto error;
   }

   a = archive_read_new();
   if (a == NULL || archive_read_support_format_tar(a) != ARCHIVE_OK)
   {
      goto error;
   }
   if (options != NULL && configure_import_filter(a, options->compression, src))
   {
      goto error;
   }
   if (archive_read_open_filename(a, src, 10240) != ARCHIVE_OK)
   {
      pgmoneta_log_error("Failed to open the tar file for reading: %s", archive_error_string(a));
      goto error;
   }

   while ((status = archive_read_next_header(a, &entry)) == ARCHIVE_OK)
   {
      if (options != NULL && options->interrupted != NULL && *options->interrupted)
      {
         goto error;
      }

      entry_size = archive_entry_size(entry);
      if (entry_size < 0 || extracted_size > UINT64_MAX - (uint64_t)entry_size)
      {
         pgmoneta_log_error("Extracted TAR size overflow");
         goto error;
      }
      extracted_size += (uint64_t)entry_size;
      if (options != NULL)
      {
         if (options->extracted_size > options->limit ||
             extracted_size > options->limit - options->extracted_size)
         {
            pgmoneta_log_error("TAR import exceeds the configured size limit: %s", src);
            goto error;
         }
         entry_path = archive_entry_pathname(entry);
         if (archive_entry_hardlink(entry) != NULL)
         {
            pgmoneta_log_error("TAR import rejects hard links: %s in %s", entry_path != NULL ? entry_path : "(unnamed)", src);
            goto error;
         }
         if (archive_entry_filetype(entry) != AE_IFREG && archive_entry_filetype(entry) != AE_IFDIR)
         {
            pgmoneta_log_error("TAR import requires a regular file or directory: %s in %s",
                               entry_path != NULL ? entry_path : "(unnamed)", src);
            goto error;
         }
      }
   }
   if (status != ARCHIVE_EOF)
   {
      pgmoneta_log_error("Failed to read TAR headers: %s", archive_error_string(a));
      goto error;
   }
   archive_read_free(a);
   a = NULL;

   /* Supplying import options enables the strict no-overwrite policy.
    * Their fields additionally enforce compression, size and file-set limits. */
   if (options != NULL)
   {
      if (options->files == NULL)
      {
         pgmoneta_log_error("TAR import requires a file map: %s", src);
         goto error;
      }
      flags |= ARCHIVE_EXTRACT_NO_OVERWRITE;
   }
   free_space = pgmoneta_free_space(dst);
   if (extracted_size > 0 && (free_space == 0 || extracted_size > (uint64_t)free_space))
   {
      pgmoneta_log_error("Not enough space to extract TAR archive: %s", src);
      goto error;
   }

   a = archive_read_new();
   if (a == NULL || archive_read_support_format_tar(a) != ARCHIVE_OK)
   {
      goto error;
   }
   if (options != NULL && configure_import_filter(a, options->compression, src))
   {
      goto error;
   }
   if (archive_read_open_filename(a, src, 10240) != ARCHIVE_OK)
   {
      pgmoneta_log_error("Failed to open the tar file for reading: %s", archive_error_string(a));
      goto error;
   }

   while ((status = archive_read_next_header(a, &entry)) == ARCHIVE_OK)
   {
      if (options != NULL && options->interrupted != NULL && *options->interrupted)
      {
         goto error;
      }

      entry_path = archive_entry_pathname(entry);
      if (entry_path == NULL)
      {
         pgmoneta_log_error("TAR entry has no pathname");
         goto error;
      }
      while (options != NULL && (entry_path[0] == '/' || pgmoneta_starts_with((char*)entry_path, "./")))
      {
         entry_path += entry_path[0] == '/' ? 1 : 2;
      }
      if (options != NULL && (strstr(entry_path, "//") != NULL || strstr(entry_path, "/./") != NULL ||
                              pgmoneta_ends_with((char*)entry_path, "/.")))
      {
         pgmoneta_log_error("TAR import rejects noncanonical path: %s in %s", entry_path, src);
         goto error;
      }
      if (options != NULL && archive_entry_filetype(entry) == AE_IFREG)
      {
         if (pgmoneta_art_contains_key(options->files, (char*)entry_path))
         {
            pgmoneta_log_error("TAR import rejects duplicate file: %s in %s", entry_path, src);
            goto error;
         }
         if (pgmoneta_art_insert(options->files, (char*)entry_path, (uintptr_t)true, ValueBool))
         {
            pgmoneta_log_error("TAR import could not track file: %s in %s", entry_path, src);
            goto error;
         }
      }
      length = pgmoneta_snprintf(dst_file_path, sizeof(dst_file_path), "%s/%s", destination, entry_path);
      if (length < 0 || (size_t)length >= sizeof(dst_file_path))
      {
         pgmoneta_log_error("TAR entry destination path is too long: %s", entry_path);
         goto error;
      }
      link = archive_entry_hardlink(entry);
      if (link != NULL)
      {
         length = pgmoneta_snprintf(link_path, sizeof(link_path), "%s/%s", destination, link);
         if (length < 0 || (size_t)length >= sizeof(link_path))
         {
            pgmoneta_log_error("TAR hard-link destination path is too long: %s", link);
            goto error;
         }
         archive_entry_set_hardlink(entry, link_path);
      }
      archive_entry_set_pathname(entry, dst_file_path);
      if (archive_read_extract(a, entry, flags) != ARCHIVE_OK)
      {
         pgmoneta_log_error("Failed to extract entry: %s", archive_error_string(a));
         goto error;
      }
   }
   if (status != ARCHIVE_EOF || archive_read_close(a) != ARCHIVE_OK)
   {
      pgmoneta_log_error("Failed to finish TAR extraction: %s", archive_error_string(a));
      goto error;
   }
   archive_read_free(a);
   if (options != NULL)
   {
      options->extracted_size += extracted_size;
   }
   free(destination);
   return 0;

error:
   free(destination);
   if (a != NULL)
   {
      archive_read_free(a);
   }
   return 1;
}

static int
configure_import_filter(struct archive* a, int compression, char* path)
{
   int status = ARCHIVE_OK;

   if (compression == COMPRESSION_CLIENT_LZ4)
   {
      status = archive_read_support_filter_lz4(a);
   }
   else if (compression == COMPRESSION_CLIENT_ZSTD)
   {
      status = archive_read_support_filter_zstd(a);
   }

   /* Libarchive can register an external decoder when native support is absent. */
   if (status == ARCHIVE_WARN)
   {
      pgmoneta_log_warn("TAR decompression for %s: %s", path, archive_error_string(a));
      return 0;
   }
   if (status != ARCHIVE_OK)
   {
      pgmoneta_log_error("Failed to configure TAR decompression for %s: %s", path, archive_error_string(a));
      return 1;
   }
   return 0;
}

static int
write_tar_directory(struct archive* a, char* src)
{
   char archive_root[MAX_PATH];
   size_t src_len = 0;
   size_t end = 0;
   char* start = NULL;
   size_t root_len = 0;

   if (src == NULL)
   {
      goto error;
   }

   src_len = strlen(src);
   end = src_len;
   while (end > 0 && src[end - 1] == '/')
   {
      end--;
   }

   if (end == 0)
   {
      goto error;
   }

   start = src;
   for (size_t i = end; i > 0; i--)
   {
      if (src[i - 1] == '/')
      {
         start = &src[i];
         break;
      }
   }

   root_len = end - (size_t)(start - src);
   if (root_len == 0 || root_len >= sizeof(archive_root))
   {
      goto error;
   }

   memset(archive_root, 0, sizeof(archive_root));
   memcpy(archive_root, start, root_len);
   archive_root[root_len] = '\0';

   return write_tar_file(a, src, archive_root);

error:
   return 1;
}

static int
write_tar_file(struct archive* a, char* src, char* dst)
{
   char real_path[MAX_PATH];
   char save_path[MAX_PATH];
   ssize_t size;
   struct archive_entry* entry = NULL;
   struct stat s;
   struct dirent* dent;
   DIR* dir = NULL;

   dir = opendir(src);
   if (!dir)
   {
      pgmoneta_log_error("Could not open directory: %s", src);
      goto error;
   }

   while ((dent = readdir(dir)) != NULL)
   {
      char* entry_name = dent->d_name;

      if (pgmoneta_compare_string(entry_name, ".") || pgmoneta_compare_string(entry_name, ".."))
      {
         continue;
      }

      pgmoneta_snprintf(real_path, sizeof(real_path), "%s/%s", src, entry_name);
      pgmoneta_snprintf(save_path, sizeof(save_path), "%s/%s", dst, entry_name);

      entry = archive_entry_new();
      if (entry == NULL)
      {
         pgmoneta_log_error("Could not create archive entry");
         goto error;
      }
      archive_entry_copy_pathname(entry, save_path);

      if (lstat(real_path, &s))
      {
         pgmoneta_log_error("Could not stat file %s", real_path);
         goto error;
      }

      if (S_ISDIR(s.st_mode))
      {
         archive_entry_set_filetype(entry, AE_IFDIR);
         archive_entry_set_perm(entry, s.st_mode);
         if (archive_write_header(a, entry) != ARCHIVE_OK)
         {
            pgmoneta_log_error("Could not write directory header: %s", archive_error_string(a));
            goto error;
         }

         archive_entry_free(entry);
         entry = NULL;

         if (write_tar_file(a, real_path, save_path))
         {
            goto error;
         }
      }
      else if (S_ISLNK(s.st_mode))
      {
         char target[MAX_PATH];
         memset(target, 0, sizeof(target));
         size = readlink(real_path, target, sizeof(target));
         if (size <= 0 || size >= (ssize_t)sizeof(target))
         {
            pgmoneta_log_error("Could not read symlink: %s", real_path);
            goto error;
         }

         target[size] = '\0';

         archive_entry_set_filetype(entry, AE_IFLNK);
         archive_entry_set_perm(entry, s.st_mode);
         archive_entry_set_symlink(entry, target);
         if (archive_write_header(a, entry) != ARCHIVE_OK)
         {
            pgmoneta_log_error("Could not write symlink header: %s", archive_error_string(a));
            goto error;
         }
      }
      else if (S_ISREG(s.st_mode))
      {
         FILE* file = NULL;

         archive_entry_set_filetype(entry, AE_IFREG);
         archive_entry_set_perm(entry, s.st_mode);
         archive_entry_set_size(entry, s.st_size);
         int status = archive_write_header(a, entry);
         if (status != ARCHIVE_OK)
         {
            pgmoneta_log_error("Could not write header: %s", archive_error_string(a));
            goto error;
         }

         file = fopen(real_path, "rb");

         if (file == NULL)
         {
            pgmoneta_log_error("Could not open file for reading: %s", real_path);
            goto error;
         }
         else
         {
            char buf[DEFAULT_BUFFER_SIZE];
            size_t bytes_read = 0;
            int has_read_error = 0;

            memset(buf, 0, sizeof(buf));
            while ((bytes_read = fread(buf, 1, sizeof(buf), file)) > 0)
            {
               if (archive_write_data(a, buf, bytes_read) < 0)
               {
                  fclose(file);
                  pgmoneta_log_error("Could not write file data: %s", archive_error_string(a));
                  goto error;
               }
               memset(buf, 0, sizeof(buf));
            }

            has_read_error = ferror(file);
            fclose(file);
            if (has_read_error)
            {
               pgmoneta_log_error("Could not read file data: %s", real_path);
               goto error;
            }
         }
      }

      archive_entry_free(entry);
      entry = NULL;
   }

   closedir(dir);
   return 0;

error:
   if (entry != NULL)
   {
      archive_entry_free(entry);
   }
   if (dir != NULL)
   {
      closedir(dir);
   }
   return 1;
}
