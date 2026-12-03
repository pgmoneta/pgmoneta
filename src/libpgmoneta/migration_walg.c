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
#include <art.h>
#include <aes.h>
#include <compression.h>
#include <info.h>
#include <logging.h>
#include <manifest.h>
#include <migration.h>
#include <utils.h>
#include <walfile.h>

#include <archive.h>
#include <archive_entry.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <inttypes.h>
#include <lz4_compression.h>
#include <stream.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vfile.h>

#define MAX_WAL_SEGMENT_SIZE (UINT64_C(1) << 30)

static char*
string_field(struct json* json, char* key)
{
   enum value_type type;
   uintptr_t value = pgmoneta_json_get_typed(json, key, &type);
   return type == ValueString ? (char*)value : NULL;
}

static uint64_t
number_field(struct json* json, char* key)
{
   enum value_type type;
   uintptr_t value = pgmoneta_json_get_typed(json, key, &type);
   return type == ValueInt64 || type == ValueUInt64 || type == ValueInt32 ||
                type == ValueUInt32
             ? value
             : 0;
}

static bool
wal_name(char* name)
{
   return name && strlen(name) == 24 && strspn(name, "0123456789ABCDEF") == 24;
}

struct tar_part
{
   char* path;
   unsigned int number;
};

struct bounded_vfile
{
   struct vfile super;
   struct vfile* destination;
   uint64_t written;
   uint64_t limit;
};

static int
bounded_vfile_write(struct vfile* vfile, void* buffer, size_t size, bool last_chunk)
{
   struct bounded_vfile* bounded = (struct bounded_vfile*)vfile;
   if (!bounded || !bounded->destination || bounded->written > bounded->limit ||
       size > bounded->limit - bounded->written ||
       bounded->destination->write(bounded->destination, buffer, size, last_chunk))
   {
      return 1;
   }
   bounded->written += size;
   return 0;
}

static int
bounded_vfile_close(struct vfile* vfile)
{
   struct bounded_vfile* bounded = (struct bounded_vfile*)vfile;
   int result = 0;
   if (bounded && bounded->destination)
   {
      result = bounded->destination->close(bounded->destination);
      free(bounded->destination);
      bounded->destination = NULL;
   }
   return result;
}

static struct vfile*
bounded_vfile_create(struct vfile* destination, uint64_t limit)
{
   struct bounded_vfile* bounded = calloc(1, sizeof(struct bounded_vfile));
   if (!bounded)
   {
      return NULL;
   }
   bounded->super.type = destination->type;
   memcpy(bounded->super.name, destination->name, sizeof(bounded->super.name));
   bounded->super.write = bounded_vfile_write;
   bounded->super.close = bounded_vfile_close;
   bounded->destination = destination;
   bounded->limit = limit;
   return (struct vfile*)bounded;
}

static int
source_file(char* path, struct stat* st)
{
   return lstat(path, st) || !S_ISREG(st->st_mode);
}

static int
open_parent(int root, char* path, char** name)
{
   char* copy = strdup(path);
   char* save = NULL;
   char* component = NULL;
   char* next = NULL;
   int parent = dup(root);

   *name = NULL;
   if (!copy || parent < 0)
   {
      free(copy);
      if (parent >= 0)
      {
         close(parent);
      }
      return -1;
   }
   component = strtok_r(copy, "/", &save);
   while (component)
   {
      next = strtok_r(NULL, "/", &save);
      if (!next)
      {
         *name = strdup(component);
         break;
      }
      if (mkdirat(parent, component, 0700) && errno != EEXIST)
      {
         close(parent);
         parent = -1;
         break;
      }
      int child = openat(parent, component, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      close(parent);
      parent = child;
      if (parent < 0)
      {
         break;
      }
      component = next;
   }
   free(copy);
   if (!*name)
   {
      close(parent);
      return -1;
   }
   return parent;
}

static int
safe_tar_path(char* path, bool directory, char* relative, size_t size)
{
   char* input = NULL;
   char* save = NULL;
   char* component = NULL;
   size_t length;
   size_t used = 0;

   if (!path || !*path || (path[0] == '/' && path[1] == '/') || strchr(path, '\\') ||
       strstr(path, "//") || strlen(path) >= size)
   {
      return 1;
   }
   relative[0] = '\0';
   input = strdup(path[0] == '/' ? path + 1 : path);
   if (!input)
   {
      return 1;
   }
   length = strlen(input);
   while (length && input[length - 1] == '/')
   {
      input[--length] = '\0';
   }
   while (pgmoneta_starts_with(input, "./"))
   {
      memmove(input, input + 2, strlen(input + 2) + 1);
   }
   if (!*input)
   {
      free(input);
      return directory ? 0 : 1;
   }
   component = strtok_r(input, "/", &save);
   while (component)
   {
      size_t component_length = strlen(component);
      if (!strcmp(component, ".") || !strcmp(component, "..") ||
          used + component_length + (used ? 1 : 0) >= size)
      {
         free(input);
         return 1;
      }
      if (used)
      {
         relative[used++] = '/';
      }
      memcpy(relative + used, component, component_length);
      used += component_length;
      relative[used] = '\0';
      component = strtok_r(NULL, "/", &save);
   }
   free(input);
   return !*relative;
}

static int
write_all(int fd, char* buffer, size_t size)
{
   size_t offset = 0;
   while (offset < size)
   {
      ssize_t written = write(fd, buffer + offset, size - offset);
      if (written < 0 && errno == EINTR)
      {
         continue;
      }
      if (written <= 0)
      {
         return 1;
      }
      offset += written;
   }
   return 0;
}

static int
decompress_walg_file(char* source, char* destination, int compression, uint64_t output_limit)
{
   struct vfile* reader = NULL;
   struct vfile* writer = NULL;
   struct vfile* bounded_writer = NULL;
   struct streamer* streamer = NULL;
   char buffer[32768];
   size_t size;
   bool last_chunk = false;
   int type = COMPRESSION_NONE;
   int result = 1;

   if (compression == COMPRESSION_CLIENT_LZ4)
   {
      type = COMPRESSION_SERVER_LZ4;
   }
   else if (compression == COMPRESSION_CLIENT_ZSTD)
   {
      type = COMPRESSION_SERVER_ZSTD;
   }
   if (type == COMPRESSION_NONE ||
       pgmoneta_vfile_create_local(source, "r", &reader) ||
       pgmoneta_vfile_create_local(destination, "wb", &writer) ||
       pgmoneta_streamer_create(STREAMER_MODE_RESTORE, ENCRYPTION_NONE, type, &streamer))
   {
      goto done;
   }
   bounded_writer = bounded_vfile_create(writer, output_limit);
   if (!bounded_writer)
   {
      goto done;
   }
   writer = NULL;
   if (type == COMPRESSION_SERVER_LZ4)
   {
      pgmoneta_compressor_destroy(streamer->compressor);
      streamer->compressor = NULL;
      if (pgmoneta_lz4_frame_decompressor_create(&streamer->compressor))
      {
         goto done;
      }
   }
   if (pgmoneta_streamer_add_destination(streamer, bounded_writer))
   {
      goto done;
   }
   bounded_writer = NULL;
   while (!last_chunk)
   {
      if (reader->read(reader, buffer, sizeof(buffer), &size, &last_chunk) ||
          pgmoneta_streamer_write(streamer, buffer, size, last_chunk))
      {
         goto done;
      }
   }
   result = 0;
done:
   pgmoneta_vfile_destroy(reader);
   pgmoneta_vfile_destroy(writer);
   pgmoneta_vfile_destroy(bounded_writer);
   pgmoneta_streamer_destroy(streamer);
   if (result)
   {
      unlink(destination);
   }
   return result;
}

static int
extract_tar(char* archive_path, char* data, int compression, uint64_t expected_size,
            uint64_t* extracted_size, struct art* files)
{
   struct archive* archive = NULL;
   struct archive_entry* entry = NULL;
   struct stat st;
   char relative[MAX_PATH];
   char buffer[32768];
   int root = -1;
   int fd = -1;
   int parent = -1;
   int status;
   char* name = NULL;
   uint64_t total = 0;
   int result = 1;

   if (source_file(archive_path, &st) ||
       (root = open(data, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0)
   {
      goto done;
   }
   archive = archive_read_new();
   if (!archive || archive_read_support_format_tar(archive) != ARCHIVE_OK ||
       (compression == COMPRESSION_CLIENT_LZ4 &&
        archive_read_support_filter_lz4(archive) != ARCHIVE_OK) ||
       (compression == COMPRESSION_CLIENT_ZSTD &&
        archive_read_support_filter_zstd(archive) != ARCHIVE_OK) ||
       archive_read_open_filename(archive, archive_path, 32768) != ARCHIVE_OK)
   {
      goto done;
   }
   while ((status = archive_read_next_header(archive, &entry)) == ARCHIVE_OK)
   {
      mode_t type = archive_entry_filetype(entry);
      la_int64_t entry_size = archive_entry_size(entry);
      if ((type != AE_IFREG && type != AE_IFDIR) || archive_entry_hardlink(entry) != NULL)
      {
         goto done;
      }
      if (safe_tar_path((char*)archive_entry_pathname(entry), type == AE_IFDIR,
                        relative, sizeof(relative)))
      {
         goto done;
      }
      if (!*relative && type == AE_IFDIR)
      {
         continue;
      }
      parent = open_parent(root, relative, &name);
      if (parent < 0)
      {
         goto done;
      }
      if (type == AE_IFDIR)
      {
         if ((mkdirat(parent, name, 0700) && errno != EEXIST) ||
             fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode) ||
             archive_read_data_skip(archive) != ARCHIVE_OK)
         {
            goto done;
         }
      }
      else
      {
         if (entry_size < 0 || *extracted_size > expected_size ||
             total > expected_size - *extracted_size ||
             (uint64_t)entry_size > expected_size - *extracted_size - total ||
             pgmoneta_art_contains_key(files, relative))
         {
            goto done;
         }
         fd = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                     archive_entry_perm(entry) & 0777);
         if (fd < 0)
         {
            goto done;
         }
         uint64_t written = 0;
         la_ssize_t bytes;
         while ((bytes = archive_read_data(archive, buffer, sizeof(buffer))) > 0)
         {
            if ((uint64_t)bytes > (uint64_t)entry_size - written ||
                write_all(fd, buffer, (size_t)bytes))
            {
               goto done;
            }
            written += (uint64_t)bytes;
         }
         if (bytes < 0 || written != (uint64_t)entry_size)
         {
            goto done;
         }
         if (close(fd))
         {
            fd = -1;
            goto done;
         }
         fd = -1;
         if (pgmoneta_art_insert(files, relative, (uintptr_t)true, ValueBool))
         {
            goto done;
         }
         total += written;
      }
      close(parent);
      parent = -1;
      free(name);
      name = NULL;
   }
   if (status != ARCHIVE_EOF || total == 0)
   {
      goto done;
   }
   if (*extracted_size > expected_size || total > expected_size - *extracted_size)
   {
      goto done;
   }
   *extracted_size += total;
   result = 0;
done:
   if (fd >= 0)
   {
      close(fd);
   }
   if (parent >= 0)
   {
      close(parent);
   }
   free(name);
   if (archive)
   {
      archive_read_close(archive);
      archive_read_free(archive);
   }
   if (root >= 0)
   {
      close(root);
   }
   return result;
}

static int
tar_part_number(char* name, unsigned int* number, int* compression)
{
   char* digits;
   char* end;
   unsigned long parsed;

   if (!pgmoneta_starts_with(name, "part_"))
   {
      return 1;
   }
   digits = name + 5;
   errno = 0;
   parsed = strtoul(digits, &end, 10);
   if (errno || end == digits || parsed == 0 || parsed > 999999 ||
       strncmp(end, ".tar.", 5))
   {
      return 1;
   }
   if (!strcmp(end, ".tar.lz4"))
   {
      *compression = COMPRESSION_CLIENT_LZ4;
   }
   else if (!strcmp(end, ".tar.zst"))
   {
      *compression = COMPRESSION_CLIENT_ZSTD;
   }
   else
   {
      return 1;
   }
   char expected[MAX_PATH];
   snprintf(expected, sizeof(expected), "part_%03lu%s", parsed, end);
   if (strcmp(name, expected))
   {
      return 1;
   }
   *number = (unsigned int)parsed;
   return 0;
}

static int
special_tar(char* name, int* compression, bool* control)
{
   char* extension = strrchr(name, '.');
   if (!extension)
   {
      return 1;
   }
   if (!strcmp(extension, ".lz4"))
   {
      *compression = COMPRESSION_CLIENT_LZ4;
   }
   else if (!strcmp(extension, ".zst"))
   {
      *compression = COMPRESSION_CLIENT_ZSTD;
   }
   else
   {
      return 1;
   }
   if (!strcmp(name, "pg_control.tar.lz4") || !strcmp(name, "pg_control.tar.zst"))
   {
      *control = true;
      return 0;
   }
   if (!strcmp(name, "backup_label.tar.lz4") || !strcmp(name, "backup_label.tar.zst"))
   {
      *control = false;
      return 0;
   }
   return 1;
}

static int
compare_tar_parts(const void* left, const void* right)
{
   const struct tar_part* a = left;
   const struct tar_part* b = right;
   return (a->number > b->number) - (a->number < b->number);
}

static int
collect_tar_parts(char* directory, struct tar_part** parts, size_t* count,
                  int* compression, char** control_path, char** label_path)
{
   DIR* dir = NULL;
   struct dirent* entry;
   struct tar_part* result = NULL;
   size_t length = 0;
   int algorithm = 0;
   char path[MAX_PATH];
   struct stat st;

   *parts = NULL;
   *count = 0;
   *control_path = NULL;
   *label_path = NULL;
   if (lstat(directory, &st) || !S_ISDIR(st.st_mode) || !(dir = opendir(directory)))
   {
      return 1;
   }
   while ((entry = readdir(dir)) != NULL)
   {
      unsigned int number = 0;
      int current = 0;
      bool control = false;
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
      {
         continue;
      }
      if (snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name) >= (int)sizeof(path) ||
          source_file(path, &st) || length >= 999999)
      {
         goto error;
      }
      if (special_tar(entry->d_name, &current, &control))
      {
         if (tar_part_number(entry->d_name, &number, &current))
         {
            goto error;
         }
      }
      else if ((control && *control_path) || (!control && *label_path))
      {
         goto error;
      }
      else if (control)
      {
         *control_path = strdup(path);
         if (!*control_path)
         {
            goto error;
         }
      }
      else
      {
         *label_path = strdup(path);
         if (!*label_path)
         {
            goto error;
         }
      }
      if (algorithm && current != algorithm)
      {
         goto error;
      }
      algorithm = current;
      if (control || !strcmp(entry->d_name, "backup_label.tar.lz4") ||
          !strcmp(entry->d_name, "backup_label.tar.zst"))
      {
         continue;
      }
      struct tar_part* grown = realloc(result, (length + 1) * sizeof(*result));
      if (!grown)
      {
         goto error;
      }
      result = grown;
      result[length].path = strdup(path);
      result[length].number = number;
      if (!result[length].path)
      {
         goto error;
      }
      length++;
   }
   if (closedir(dir))
   {
      dir = NULL;
      goto error;
   }
   dir = NULL;
   if (!length)
   {
      goto error;
   }
   qsort(result, length, sizeof(*result), compare_tar_parts);
   for (size_t i = 0; i < length; i++)
   {
      if (result[i].number != i + 1)
      {
         goto error;
      }
   }
   *parts = result;
   *count = length;
   *compression = algorithm;
   return 0;
error:
   if (dir)
   {
      closedir(dir);
   }
   for (size_t i = 0; i < length; i++)
   {
      free(result[i].path);
   }
   free(result);
   free(*control_path);
   free(*label_path);
   *control_path = NULL;
   *label_path = NULL;
   return 1;
}

static int
has_external_tablespaces(struct json* sentinel)
{
   struct json* spec = NULL;
   struct json* tablespaces = NULL;
   enum value_type type;
   uintptr_t value;

   value = pgmoneta_json_get_typed(sentinel, "Spec", &type);
   if (!value)
   {
      value = pgmoneta_json_get_typed(sentinel, "spec", &type);
   }
   if (!value)
   {
      return type == ValueNone ? 0 : 1;
   }
   if (type != ValueJSON)
   {
      return 1;
   }
   spec = (struct json*)value;
   value = pgmoneta_json_get_typed(spec, "tablespaces", &type);
   if (!value || type != ValueJSON)
   {
      return 1;
   }
   tablespaces = (struct json*)value;
   return tablespaces->type != JSONArray || pgmoneta_json_array_length(tablespaces) != 0;
}

static int
copy_wal_segment(char* repository, char* data, char* name, uint64_t system_id,
                 uint32_t timeline, uint32_t* segment_size)
{
   char source[MAX_PATH];
   char candidate[MAX_PATH];
   char destination[MAX_PATH];
   char* suffixes[] = {".lz4", ".zst", ""};
   int compressions[] = {COMPRESSION_CLIENT_LZ4, COMPRESSION_CLIENT_ZSTD, COMPRESSION_NONE};
   int compression = -1;
   int matches = 0;
   struct stat st;
   struct xlog_long_page_header_data header;
   char expected[25];
   FILE* file = NULL;

   for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++)
   {
      if (snprintf(candidate, sizeof(candidate), "%s/wal_005/%s%s", repository, name, suffixes[i]) >= (int)sizeof(candidate))
      {
         return 1;
      }
      if (lstat(candidate, &st) == 0)
      {
         if (!S_ISREG(st.st_mode))
         {
            return 1;
         }
         if (!matches)
         {
            memcpy(source, candidate, strlen(candidate) + 1);
         }
         compression = compressions[i];
         matches++;
      }
      else if (errno != ENOENT)
      {
         return 1;
      }
   }
   if (matches != 1 ||
       snprintf(destination, sizeof(destination), "%s/pg_wal/%s", data, name) >= (int)sizeof(destination))
   {
      return 1;
   }
   if (compression == COMPRESSION_NONE)
   {
      if (pgmoneta_copy_file(source, destination, NULL))
      {
         return 1;
      }
   }
   else if (decompress_walg_file(source, destination, compression, MAX_WAL_SEGMENT_SIZE))
   {
      return 1;
   }
   if (stat(destination, &st) || !(file = fopen(destination, "rb")))
   {
      return 1;
   }
   bool ok = fread(&header, sizeof(header), 1, file) == 1;
   fclose(file);
   if (!ok)
   {
      unlink(destination);
      return 1;
   }
   uint64_t address = header.std.xlp_pageaddr;
   if (header.xlp_sysid != system_id || header.xlp_seg_size != (uint32_t)st.st_size ||
       header.xlp_seg_size < (1U << 20) || header.xlp_seg_size > (1U << 30) ||
       (header.xlp_seg_size & (header.xlp_seg_size - 1)) ||
       (*segment_size && *segment_size != header.xlp_seg_size))
   {
      unlink(destination);
      return 1;
   }
   snprintf(expected, sizeof(expected), "%08X%08X%08X", timeline,
            (uint32_t)(address >> 32), (uint32_t)address / header.xlp_seg_size);
   if (strcmp(expected, name) || address % header.xlp_seg_size)
   {
      unlink(destination);
      return 1;
   }
   *segment_size = header.xlp_seg_size;
   return 0;
}

static int
fetch_wal(char* repo, char* data, struct json* sentinel, struct backup* backup)
{
   char* first = string_field(sentinel, "StartWalFileName");
   char* last = string_field(sentinel, "EndWalFileName");
   uint64_t start = number_field(sentinel, "LSN");
   uint64_t end = number_field(sentinel, "FinishLSN");
   uint64_t system_id = number_field(sentinel, "SystemIdentifier");
   struct stat st;
   char path[MAX_PATH];
   char name[25];
   uint32_t size = 0;
   uint32_t timeline;

   if (!wal_name(first) || !wal_name(last) || !start || end <= start || !system_id ||
       strncmp(first, last, 8) || strcmp(first, last) > 0 ||
       sscanf(first, "%8X", &timeline) != 1 || !timeline)
   {
      return 1;
   }
   if (snprintf(path, sizeof(path), "%s/pg_wal", data) >= (int)sizeof(path) ||
       lstat(path, &st) || !S_ISDIR(st.st_mode))
   {
      return 1;
   }
   strcpy(name, first);
   strcpy(backup->wal, first);
   backup->start_timeline = timeline;
   backup->end_timeline = timeline;
   backup->start_lsn_hi32 = start >> 32;
   backup->start_lsn_lo32 = (uint32_t)start;
   backup->end_lsn_hi32 = end >> 32;
   backup->end_lsn_lo32 = (uint32_t)end;
   for (;;)
   {
      if (copy_wal_segment(repo, data, name, system_id, timeline, &size) ||
          snprintf(path, sizeof(path), "%s/pg_wal/%s", data, name) >= (int)sizeof(path))
      {
         return 1;
      }
      struct xlog_long_page_header_data header;
      FILE* file = fopen(path, "rb");
      if (!file)
      {
         return 1;
      }
      bool ok = fread(&header, sizeof(header), 1, file) == 1;
      fclose(file);
      if (!ok)
      {
         return 1;
      }
      uint64_t address = header.std.xlp_pageaddr;
      if (!strcmp(name, first) && address / size != (start - 1) / size)
      {
         return 1;
      }
      if (address / size == (end - 1) / size)
      {
         return strcmp(name, last) != 0;
      }
      if (strcmp(name, last) >= 0 || address / size > (end - 1) / size)
      {
         return 1;
      }
      address += size;
      snprintf(name, sizeof(name), "%08X%08X%08X", timeline,
               (uint32_t)(address >> 32), (uint32_t)address / size);
   }
}
static int
write_manifests(char* data, char* directory, struct backup* backup, uint64_t system_id)
{
   struct csv_writer* writer = NULL;
   struct json* manifest = NULL;
   struct json* files = NULL;
   struct json* ranges = NULL;
   struct json* range = NULL;
   char* pg_manifest = pgmoneta_format_and_append(NULL, "%s/backup_manifest", data);
   char* csv = pgmoneta_format_and_append(NULL, "%s/backup.manifest", directory);
   char* paths[] = {data, NULL};
   FTS* tree = NULL;
   FTSENT* item;
   char start[20], end[20];
   int result = 1;

   if (!pg_manifest || !csv || pgmoneta_json_create(&manifest) || pgmoneta_json_create(&files) ||
       pgmoneta_json_create(&ranges) || pgmoneta_json_create(&range) ||
       pgmoneta_csv_writer_init(csv, &writer) || !(tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL)))
   {
      goto done;
   }
   while ((errno = 0, item = fts_read(tree)) != NULL)
   {
      if (item->fts_level && (strpbrk(item->fts_name, ",\"\\") || strcspn(item->fts_name, "\r\n") < strlen(item->fts_name)))
      {
         pgmoneta_log_error("Cannot represent file name in backup manifest: %s", item->fts_name);
         goto done;
      }
      if (item->fts_info == FTS_D || item->fts_info == FTS_DP)
      {
         continue;
      }
      if (item->fts_info != FTS_F)
      {
         goto done;
      }
      char* relative = item->fts_path + strlen(data) + 1;
      uint64_t size = item->fts_statp->st_size;
      backup->restore_size += size;
      backup->biggest_file_size = MAX(backup->biggest_file_size, size);
      if (pgmoneta_starts_with(relative, "pg_wal/") || !strcmp(relative, "backup_manifest"))
      {
         continue;
      }
      struct json* file = NULL;
      if (pgmoneta_get_file_manifest(item->fts_path, relative, item->fts_statp->st_mtime, &file))
      {
         goto done;
      }
      char* columns[] = {relative, (char*)pgmoneta_json_get(file, MANIFEST_FILE_KEY_CHECKSUM)};
      if (pgmoneta_csv_write(writer, MANIFEST_COLUMN_COUNT, columns) || pgmoneta_json_append(files, (uintptr_t)file, ValueJSON))
      {
         pgmoneta_json_destroy(file);
         goto done;
      }
   }
   if (errno || pgmoneta_manifest_write_directory_entries(writer, data, ""))
   {
      goto done;
   }
   snprintf(start, sizeof(start), "%X/%X", backup->start_lsn_hi32, backup->start_lsn_lo32);
   snprintf(end, sizeof(end), "%X/%X", backup->end_lsn_hi32, backup->end_lsn_lo32);
   pgmoneta_json_put(range, "Timeline", backup->start_timeline, ValueInt32);
   pgmoneta_json_put(range, "Start-LSN", (uintptr_t)start, ValueString);
   pgmoneta_json_put(range, "End-LSN", (uintptr_t)end, ValueString);
   pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON);
   range = NULL;
   pgmoneta_json_put(manifest, MANIFEST_KEY_WAL_RANGES, (uintptr_t)ranges, ValueJSON);
   ranges = NULL;
   pgmoneta_json_put(manifest, MANIFEST_KEY_FILES, (uintptr_t)files, ValueJSON);
   files = NULL;
   int version = backup->major_version >= 17 ? 2 : 1;
   pgmoneta_json_put(manifest, MANIFEST_KEY_VERSION, version, ValueInt32);
   if (version == 2)
   {
      pgmoneta_json_put(manifest, MANIFEST_KEY_SYS_IDENTIFIER, system_id, ValueUInt64);
   }
   result = pgmoneta_write_postgresql_manifest(manifest, pg_manifest);
done:
   if (tree)
   {
      fts_close(tree);
   }
   if (writer && pgmoneta_csv_writer_destroy(writer))
   {
      result = 1;
   }
   pgmoneta_json_destroy(manifest);
   pgmoneta_json_destroy(files);
   pgmoneta_json_destroy(ranges);
   pgmoneta_json_destroy(range);
   free(pg_manifest);
   free(csv);
   return result;
}

int
pgmoneta_migrate_walg(char* backup_id, char* server)
{
   struct main_configuration* config = (struct main_configuration*)shmem;
   char* repo = config->muse.source_data_dir;
   char* sentinel_path = NULL;
   char* backup_root = NULL;
   char* metadata_path = NULL;
   char* parts_dir = NULL;
   char* control_path = NULL;
   char* label_path = NULL;
   char* root = NULL;
   char* stage = NULL;
   char* stage_root = NULL;
   char* directory = NULL;
   char* data = NULL;
   char* target = NULL;
   char* checkpoint = NULL;
   char* start = NULL;
   char* start_time = NULL;
   uint64_t start_lsn;
   uint64_t finish_lsn;
   uint64_t system_id;
   uint64_t expected_size;
   uint64_t extracted_size = 0;
   uint64_t checkpoint_lsn;
   struct json* sentinel = NULL;
   struct json* metadata = NULL;
   struct tar_part* parts = NULL;
   size_t part_count = 0;
   struct art* files = NULL;
   int source_compression = 0;
   struct backup* backup = calloc(1, sizeof(struct backup));
   struct tm timestamp = {0};
   bool staged = false;
   bool label_present = false;
   int result = 1;
   struct stat st;

   if (!backup || !backup_id || !server || !pgmoneta_starts_with(backup_id, "base_") || !wal_name(backup_id + 5) ||
       !*server || strchr(server, '/') || !strcmp(server, ".") || !strcmp(server, "..") || !*config->base_dir)
   {
      pgmoneta_log_error("Specify a named full WAL-G backup, target server and base directory");
      goto done;
   }
   sentinel_path = pgmoneta_format_and_append(NULL, "%s/basebackups_005/%s_backup_stop_sentinel.json", repo, backup_id);
   backup_root = pgmoneta_format_and_append(NULL, "%s/basebackups_005/%s", repo, backup_id);
   metadata_path = pgmoneta_format_and_append(NULL, "%s/metadata.json", backup_root);
   parts_dir = pgmoneta_format_and_append(NULL, "%s/tar_partitions", backup_root);
   if (!sentinel_path || !backup_root || !metadata_path || !parts_dir ||
       lstat(backup_root, &st) || !S_ISDIR(st.st_mode) ||
       source_file(sentinel_path, &st) || pgmoneta_json_read_file(sentinel_path, &sentinel) ||
       source_file(metadata_path, &st) || pgmoneta_json_read_file(metadata_path, &metadata) ||
       pgmoneta_json_contains_key(sentinel, "DeltaFrom") ||
       pgmoneta_json_contains_key(sentinel, "DeltaLSN") ||
       pgmoneta_json_contains_key(sentinel, "DeltaFullName") ||
       pgmoneta_json_contains_key(sentinel, "DeltaCount") ||
       pgmoneta_json_contains_key(sentinel, "DeltaFromLSN") ||
       pgmoneta_json_contains_key(sentinel, "DeltaChkpNum") ||
       has_external_tablespaces(sentinel))
   {
      pgmoneta_log_error("Expected a complete local full WAL-G backup without external tablespaces: %s", backup_id);
      goto done;
   }
   int version = number_field(sentinel, "PgVersion");
   start_lsn = number_field(sentinel, "LSN");
   finish_lsn = number_field(sentinel, "FinishLSN");
   system_id = number_field(sentinel, "SystemIdentifier");
   expected_size = number_field(sentinel, "UncompressedSize");
   start_time = string_field(metadata, "start_time");
   if (!start_time)
   {
      start_time = string_field(sentinel, "StartTime");
   }
   char* time_end = start_time ? strptime(start_time, "%Y-%m-%dT%H:%M:%S", &timestamp) : NULL;
   if (time_end && *time_end == '.')
   {
      time_end++;
      while (*time_end >= '0' && *time_end <= '9')
      {
         time_end++;
      }
   }
   if (version < 150000 || !start_time || !time_end || strcmp(time_end, "Z") ||
       !start_lsn || finish_lsn <= start_lsn || !system_id || !expected_size ||
       number_field(metadata, "pg_version") != (uint64_t)version ||
       number_field(metadata, "start_lsn") != start_lsn ||
       number_field(metadata, "finish_lsn") != finish_lsn ||
       number_field(metadata, "system_identifier") != system_id ||
       !wal_name(string_field(sentinel, "StartWalFileName")) ||
       !wal_name(string_field(sentinel, "EndWalFileName")) ||
       !strftime(backup->label, sizeof(backup->label), "%Y%m%d%H%M%S", &timestamp))
   {
      pgmoneta_log_error("Missing or inconsistent WAL-G full-backup metadata");
      goto done;
   }
   if (collect_tar_parts(parts_dir, &parts, &part_count, &source_compression,
                         &control_path, &label_path))
   {
      pgmoneta_log_error("Missing or malformed WAL-G tar partitions for %s", backup_id);
      goto done;
   }
   if (!control_path || source_file(control_path, &st) || pgmoneta_art_create(&files))
   {
      pgmoneta_log_error("WAL-G backup is encrypted, incomplete, or uses tablespaces: %s", backup_id);
      goto done;
   }
   label_present = label_path != NULL;
   backup->major_version = version / 10000;
   backup->minor_version = version % 10000;
   backup->type = TYPE_FULL;
   backup->valid = VALID_TRUE;
   backup->encryption = config->common.encryption;
   backup->compression = config->compression_type;

   root = pgmoneta_format_and_append(NULL, "%s/%s/backup", config->base_dir, server);
   if (!root)
   {
      goto done;
   }
   target = pgmoneta_format_and_append(NULL, "%s/%s", root, backup->label);
   stage = pgmoneta_format_and_append(NULL, "%s/%s/.muse-XXXXXX", config->base_dir, server);
   if (!target || !stage || pgmoneta_mkdir(root) || pgmoneta_exists(target) || !mkdtemp(stage))
   {
      pgmoneta_log_error("Cannot stage new backup for %s", target);
      goto done;
   }
   staged = true;
   stage_root = pgmoneta_format_and_append(NULL, "%s/", stage);
   directory = pgmoneta_format_and_append(NULL, "%s/%s", stage, backup->label);
   data = pgmoneta_format_and_append(NULL, "%s/%s/data", stage, backup->label);
   if (!stage_root || !directory || !data || pgmoneta_mkdir(data))
   {
      goto done;
   }
   for (size_t i = 0; i < part_count; i++)
   {
      if (parts[i].number != i + 1 ||
          extract_tar(parts[i].path, data, source_compression, expected_size,
                      &extracted_size, files))
      {
         pgmoneta_log_error("Failed to extract WAL-G backup partition %s", parts[i].path);
         goto done;
      }
   }
   if (extract_tar(control_path, data, source_compression, expected_size,
                   &extracted_size, files))
   {
      pgmoneta_log_error("Failed to extract WAL-G pg_control archive");
      goto done;
   }
   if (label_present &&
       extract_tar(label_path, data, source_compression, expected_size,
                   &extracted_size, files))
   {
      pgmoneta_log_error("Failed to extract WAL-G backup_label archive");
      goto done;
   }
   if (pgmoneta_art_contains_key(files, "tablespace_map"))
   {
      char* tablespace_map = pgmoneta_format_and_append(NULL, "%s/tablespace_map", data);
      if (!tablespace_map || lstat(tablespace_map, &st) || !S_ISREG(st.st_mode) || st.st_size)
      {
         free(tablespace_map);
         pgmoneta_log_error("WAL-G backup uses external tablespaces");
         goto done;
      }
      free(tablespace_map);
   }
   if (!pgmoneta_art_contains_key(files, "PG_VERSION") ||
       !pgmoneta_art_contains_key(files, "global/pg_control") ||
       !pgmoneta_art_contains_key(files, "backup_label"))
   {
      pgmoneta_log_error("WAL-G backup is missing required PostgreSQL files");
      goto done;
   }
   if (extracted_size != expected_size)
   {
      pgmoneta_log_error("WAL-G backup contents are incomplete (%" PRIu64 " of %" PRIu64 " bytes)",
                         extracted_size, expected_size);
      goto done;
   }
   char* wal_dir = pgmoneta_format_and_append(NULL, "%s/pg_wal", data);
   if (!wal_dir || (lstat(wal_dir, &st) && (errno != ENOENT || pgmoneta_mkdir(wal_dir))) ||
       (!lstat(wal_dir, &st) && !S_ISDIR(st.st_mode)))
   {
      free(wal_dir);
      goto done;
   }
   free(wal_dir);
   if (pgmoneta_read_start_wal_location(data, &start) || pgmoneta_string_to_lsn(start, &start_lsn) ||
       start_lsn != number_field(sentinel, "LSN") || pgmoneta_read_checkpoint_info(data, &checkpoint) ||
       pgmoneta_string_to_lsn(checkpoint, &checkpoint_lsn) || fetch_wal(repo, data, sentinel, backup) ||
       write_manifests(data, directory, backup, system_id))
   {
      pgmoneta_log_error("Failed to validate data or import recovery WAL for %s", backup_id);
      goto done;
   }
   if ((backup->compression != COMPRESSION_NONE && pgmoneta_compress_directory(-1, data, backup->compression, NULL, NULL)) ||
       (backup->encryption != ENCRYPTION_NONE && pgmoneta_encrypt_directory(-1, data, NULL, NULL)))
   {
      goto done;
   }
   backup->checkpoint_lsn_hi32 = checkpoint_lsn >> 32;
   backup->checkpoint_lsn_lo32 = (uint32_t)checkpoint_lsn;
   backup->backup_size = pgmoneta_directory_size(directory);
   if (pgmoneta_save_info(stage_root, backup) || pgmoneta_exists(target) || rename(directory, target))
   {
      pgmoneta_log_error("Failed to publish backup %s", target);
      goto done;
   }
   result = 0;
done:
   if (staged)
   {
      pgmoneta_delete_directory(stage);
   }
   for (size_t i = 0; i < part_count; i++)
   {
      free(parts[i].path);
   }
   free(parts);
   pgmoneta_art_destroy(files);
   pgmoneta_json_destroy(sentinel);
   pgmoneta_json_destroy(metadata);
   free(backup);
   free(checkpoint);
   free(start);
   free(target);
   free(data);
   free(directory);
   free(stage_root);
   free(stage);
   free(root);
   free(label_path);
   free(control_path);
   free(parts_dir);
   free(metadata_path);
   free(backup_root);
   free(sentinel_path);
   return result;
}
