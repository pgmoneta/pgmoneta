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
#include <security.h>
#include <utils.h>
#include <walfile.h>
#include <walfile/pg_control.h>

#include <tar.h>
#include <extraction.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_WAL_SEGMENT_SIZE (UINT64_C(1) << 30)

struct tar_part
{
   char* path;
   unsigned int number;
};

static volatile sig_atomic_t interrupted = 0;

static int set_backup_label(char* start_time, char* label, size_t size);
static char* string_field(struct json* json, char* key);
static uint64_t number_field(struct json* json, char* key);
static bool wal_name(char* name);
static int validate_cluster(char* data, int major, uint64_t system_id);
static int source_file(char* path, struct stat* st);
static int tar_part_number(char* name, unsigned int* number, int* compression);
static int special_tar(char* name, int* compression, bool* control);
static int compare_tar_parts(const void* left, const void* right);
static int collect_tar_parts(char* directory, struct tar_part** parts, size_t* count, int* compression, char** control_path, char** label_path);
static int has_external_tablespaces(struct json* sentinel);
static int copy_wal_segment(char* repository, char* data, char* workspace, char* name, uint64_t system_id, uint32_t timeline, uint32_t* segment_size);
static int fetch_wal(char* repo, char* data, char* workspace, struct json* sentinel, struct backup* backup);
static int write_manifests(char* data, char* directory, struct backup* backup, uint64_t system_id);

void
pgmoneta_interrupt_walg(int signal_number)
{
   interrupted = signal_number;
}

int
pgmoneta_migrate_walg(char* backup_id, char* server, char* workspace, bool dry_run)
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
   char* wal_dir = NULL;
   char* tablespace_map = NULL;
   uint64_t start_lsn;
   uint64_t finish_lsn;
   uint64_t system_id;
   uint64_t expected_size;
   struct tar_options tar_options = {0};
   uint64_t checkpoint_lsn;
   struct json* sentinel = NULL;
   struct json* metadata = NULL;
   struct tar_part* parts = NULL;
   size_t part_count = 0;
   struct art* files = NULL;
   int source_compression = 0;
   uint64_t version = 0;
   struct backup* backup = calloc(1, sizeof(struct backup));
   bool staged = false;
   bool label_present = false;
   int result = 1;
   struct stat st;

   if (!backup || !backup_id || !server)
   {
      goto invalid_arguments;
   }
   if (!pgmoneta_starts_with(backup_id, "base_") || !wal_name(backup_id + 5))
   {
      goto invalid_arguments;
   }
   if (!*server || strchr(server, '/'))
   {
      goto invalid_arguments;
   }
   if (pgmoneta_compare_string(server, ".") || pgmoneta_compare_string(server, ".."))
   {
      goto invalid_arguments;
   }
   if (!*config->base_dir)
   {
      goto invalid_arguments;
   }
   sentinel_path = pgmoneta_format_and_append(NULL, "%s/basebackups_005/%s_backup_stop_sentinel.json", repo, backup_id);
   backup_root = pgmoneta_format_and_append(NULL, "%s/basebackups_005/%s", repo, backup_id);
   metadata_path = pgmoneta_format_and_append(NULL, "%s/metadata.json", backup_root);
   parts_dir = pgmoneta_format_and_append(NULL, "%s/tar_partitions", backup_root);
   if (!sentinel_path || !backup_root)
   {
      goto incomplete_backup;
   }
   if (!metadata_path || !parts_dir)
   {
      goto incomplete_backup;
   }
   if (lstat(backup_root, &st) || !S_ISDIR(st.st_mode))
   {
      goto incomplete_backup;
   }
   if (source_file(sentinel_path, &st) || pgmoneta_json_read_file(sentinel_path, &sentinel))
   {
      goto incomplete_backup;
   }
   if (source_file(metadata_path, &st) || pgmoneta_json_read_file(metadata_path, &metadata))
   {
      goto incomplete_backup;
   }
   if (pgmoneta_json_contains_key(sentinel, "DeltaFrom") || pgmoneta_json_contains_key(sentinel, "DeltaLSN"))
   {
      goto incomplete_backup;
   }
   if (pgmoneta_json_contains_key(sentinel, "DeltaFullName") || pgmoneta_json_contains_key(sentinel, "DeltaCount"))
   {
      goto incomplete_backup;
   }
   if (pgmoneta_json_contains_key(sentinel, "DeltaFromLSN") || pgmoneta_json_contains_key(sentinel, "DeltaChkpNum"))
   {
      goto incomplete_backup;
   }
   if (has_external_tablespaces(sentinel))
   {
      goto incomplete_backup;
   }
   version = number_field(sentinel, "PgVersion");
   start_lsn = number_field(sentinel, "LSN");
   finish_lsn = number_field(sentinel, "FinishLSN");
   system_id = number_field(sentinel, "SystemIdentifier");
   expected_size = number_field(sentinel, "UncompressedSize");
   start_time = string_field(metadata, "start_time");
   if (!start_time)
   {
      start_time = string_field(sentinel, "StartTime");
   }
   if (version < 150000 || version >= 200000 || !start_lsn)
   {
      goto invalid_metadata;
   }
   if (finish_lsn <= start_lsn || !system_id)
   {
      goto invalid_metadata;
   }
   if (!expected_size || number_field(metadata, "pg_version") != version)
   {
      goto invalid_metadata;
   }
   if (number_field(metadata, "start_lsn") != start_lsn || number_field(metadata, "finish_lsn") != finish_lsn)
   {
      goto invalid_metadata;
   }
   if (number_field(metadata, "system_identifier") != system_id || !wal_name(string_field(sentinel, "StartWalFileName")))
   {
      goto invalid_metadata;
   }
   if (!wal_name(string_field(sentinel, "EndWalFileName")))
   {
      goto invalid_metadata;
   }
   if (set_backup_label(start_time, backup->label, sizeof(backup->label)))
   {
      pgmoneta_log_error("Invalid WAL-G backup start time");
      goto error;
   }
   if (collect_tar_parts(parts_dir, &parts, &part_count, &source_compression,
                         &control_path, &label_path))
   {
      pgmoneta_log_error("Missing or malformed WAL-G tar partitions for %s", backup_id);
      goto error;
   }
   if (!control_path || source_file(control_path, &st) || pgmoneta_art_create(&files))
   {
      pgmoneta_log_error("WAL-G backup is encrypted, incomplete, or uses tablespaces: %s", backup_id);
      goto error;
   }
   label_present = label_path != NULL;
   backup->major_version = version / 10000;
   backup->minor_version = version % 10000;
   backup->type = TYPE_FULL;
   backup->valid = VALID_TRUE;
   backup->encryption = config->common.encryption;
   backup->compression = config->compression_type;

   if (dry_run)
   {
      pgmoneta_log_info("WAL-G full-backup metadata validated: %s (label %s)", backup_id, backup->label);
      result = 0;
      goto cleanup;
   }
   if (!workspace || !pgmoneta_is_directory(workspace))
   {
      pgmoneta_log_error("WAL-G migration requires a workspace directory");
      goto error;
   }

   root = pgmoneta_format_and_append(NULL, "%s/%s/backup", config->base_dir, server);
   if (!root)
   {
      goto error;
   }
   target = pgmoneta_format_and_append(NULL, "%s/%s", root, backup->label);
   stage = pgmoneta_format_and_append(NULL, "%s/%s/.muse-XXXXXX", config->base_dir, server);
   if (!target || !stage)
   {
      pgmoneta_log_error("Cannot stage new backup for %s", target);
      goto error;
   }
   if (pgmoneta_mkdir(root) || pgmoneta_exists(target))
   {
      pgmoneta_log_error("Cannot stage new backup for %s", target);
      goto error;
   }
   if (!mkdtemp(stage))
   {
      pgmoneta_log_error("Cannot stage new backup for %s", target);
      goto error;
   }
   staged = true;
   stage_root = pgmoneta_format_and_append(NULL, "%s/", stage);
   directory = pgmoneta_format_and_append(NULL, "%s/%s", stage, backup->label);
   data = pgmoneta_format_and_append(NULL, "%s/%s/data", stage, backup->label);
   if (!stage_root || !directory)
   {
      goto error;
   }
   if (!data || pgmoneta_mkdir(data))
   {
      goto error;
   }
   tar_options.compression = source_compression;
   tar_options.limit = expected_size;
   tar_options.files = files;
   tar_options.interrupted = &interrupted;
   for (size_t i = 0; i < part_count; i++)
   {
      if (parts[i].number != i + 1 ||
          pgmoneta_untar(parts[i].path, data, &tar_options))
      {
         pgmoneta_log_error("Failed to extract WAL-G backup partition %s", parts[i].path);
         goto error;
      }
   }
   if (pgmoneta_untar(control_path, data, &tar_options))
   {
      pgmoneta_log_error("Failed to extract WAL-G pg_control archive");
      goto error;
   }
   if (label_present &&
       pgmoneta_untar(label_path, data, &tar_options))
   {
      pgmoneta_log_error("Failed to extract WAL-G backup_label archive");
      goto error;
   }
   if (pgmoneta_art_contains_key(files, "tablespace_map"))
   {
      tablespace_map = pgmoneta_format_and_append(NULL, "%s/tablespace_map", data);
      if (!tablespace_map || lstat(tablespace_map, &st))
      {
         free(tablespace_map);
         pgmoneta_log_error("WAL-G backup uses external tablespaces");
         goto error;
      }
      if (!S_ISREG(st.st_mode) || st.st_size)
      {
         free(tablespace_map);
         pgmoneta_log_error("WAL-G backup uses external tablespaces");
         goto error;
      }
      free(tablespace_map);
   }
   if (!pgmoneta_art_contains_key(files, "PG_VERSION") ||
       !pgmoneta_art_contains_key(files, "global/pg_control") ||
       !pgmoneta_art_contains_key(files, "backup_label"))
   {
      pgmoneta_log_error("WAL-G backup is missing required PostgreSQL files");
      goto error;
   }
   if (tar_options.extracted_size != expected_size)
   {
      pgmoneta_log_error("WAL-G backup contents are incomplete (%" PRIu64 " of %" PRIu64 " bytes)",
                         tar_options.extracted_size, expected_size);
      goto error;
   }
   if (validate_cluster(data, (int)(version / 10000), system_id))
   {
      goto error;
   }
   wal_dir = pgmoneta_format_and_append(NULL, "%s/pg_wal", data);
   if (!wal_dir)
   {
      goto error;
   }
   if (lstat(wal_dir, &st))
   {
      if (errno != ENOENT || pgmoneta_mkdir(wal_dir))
      {
         goto error;
      }
   }
   else if (!S_ISDIR(st.st_mode))
   {
      goto error;
   }
   if (pgmoneta_read_start_wal_location(data, &start) || pgmoneta_string_to_lsn(start, &start_lsn))
   {
      pgmoneta_log_error("Failed to validate data or import recovery WAL for %s", backup_id);
      goto error;
   }
   if (start_lsn != number_field(sentinel, "LSN") || pgmoneta_read_checkpoint_info(data, &checkpoint))
   {
      pgmoneta_log_error("Failed to validate data or import recovery WAL for %s", backup_id);
      goto error;
   }
   if (pgmoneta_string_to_lsn(checkpoint, &checkpoint_lsn) || fetch_wal(repo, data, workspace, sentinel, backup))
   {
      pgmoneta_log_error("Failed to validate data or import recovery WAL for %s", backup_id);
      goto error;
   }
   if (write_manifests(data, directory, backup, system_id))
   {
      pgmoneta_log_error("Failed to validate data or import recovery WAL for %s", backup_id);
      goto error;
   }
   if (interrupted)
   {
      goto error;
   }
   if (backup->compression != COMPRESSION_NONE && pgmoneta_compress_directory(-1, data, backup->compression, NULL, NULL))
   {
      goto error;
   }
   if (backup->encryption != ENCRYPTION_NONE && pgmoneta_encrypt_directory(-1, data, NULL, NULL))
   {
      goto error;
   }
   backup->checkpoint_lsn_hi32 = checkpoint_lsn >> 32;
   backup->checkpoint_lsn_lo32 = (uint32_t)checkpoint_lsn;
   if (pgmoneta_write_backup_sha512(directory, -1, NULL))
   {
      pgmoneta_log_error("Failed to write data checksums for %s", directory);
      goto error;
   }

   backup->backup_size = pgmoneta_directory_size(directory);
   if (pgmoneta_save_info(stage_root, backup) || pgmoneta_exists(target) || interrupted || rename(directory, target))
   {
      pgmoneta_log_error("Failed to publish backup %s", target);
      goto error;
   }
   result = 0;
   goto cleanup;

invalid_arguments:
   pgmoneta_log_error("Specify a named full WAL-G backup, target server and base directory");
   goto error;

incomplete_backup:
   pgmoneta_log_error("Expected a complete local full WAL-G backup without external tablespaces: %s", backup_id);
   goto error;

invalid_metadata:
   pgmoneta_log_error("Missing or inconsistent WAL-G full-backup metadata");
   goto error;

error:
   if (interrupted)
   {
      pgmoneta_log_info("WAL-G import interrupted");
   }
   result = 1;
cleanup:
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
   free(wal_dir);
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

static int
validate_cluster(char* data, int major, uint64_t system_id)
{
   char path[MAX_PATH];
   char version[16];
   char expected[16];
   int length;
   size_t size;
   FILE* file = NULL;
   struct control_file_data* control = NULL;
   uint64_t control_system_id = 0;
   int control_major = 0;
   int result = 1;

   length = pgmoneta_snprintf(path, sizeof(path), "%s/PG_VERSION", data);
   if (length < 0 || (size_t)length >= sizeof(path))
   {
      goto cleanup;
   }
   file = fopen(path, "rb");
   if (file == NULL)
   {
      goto cleanup;
   }
   length = pgmoneta_snprintf(expected, sizeof(expected), "%d\n", major);
   size = fread(version, 1, sizeof(version), file);
   if (ferror(file) || size != (size_t)length || memcmp(version, expected, size) != 0)
   {
      pgmoneta_log_error("WAL-G PG_VERSION does not match sentinel PostgreSQL version %d", major);
      goto cleanup;
   }

   if (pgmoneta_read_control_data_version(major, data, &control))
   {
      pgmoneta_log_error("Invalid WAL-G pg_control");
      goto cleanup;
   }
   switch (control->version)
   {
      case CONTROL_FILE_V15:
         control_major = 15;
         control_system_id = control->data.v15.system_identifier;
         break;
      case CONTROL_FILE_V16:
         control_major = 16;
         control_system_id = control->data.v16.system_identifier;
         break;
      case CONTROL_FILE_V17:
         control_major = 17;
         control_system_id = control->data.v17.system_identifier;
         break;
      case CONTROL_FILE_V18:
         control_major = 18;
         control_system_id = control->data.v18.system_identifier;
         break;
      case CONTROL_FILE_V19:
         control_major = 19;
         control_system_id = control->data.v19.system_identifier;
         break;
      default:
         break;
   }
   if (control_major != major || control_system_id != system_id)
   {
      pgmoneta_log_error("WAL-G pg_control does not match sentinel PostgreSQL version or system identifier");
      goto cleanup;
   }
   result = 0;

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   free(control);
   return result;
}

static int
set_backup_label(char* start_time, char* label, size_t size)
{
   struct tm timestamp = {0};
   struct tm local_timestamp;
   char* end = NULL;
   time_t started;

   if (start_time == NULL)
   {
      goto error;
   }
   end = strptime(start_time, "%Y-%m-%dT%H:%M:%S", &timestamp);
   if (end != NULL && *end == '.')
   {
      end++;
      while (*end >= '0' && *end <= '9')
      {
         end++;
      }
   }
   if (end == NULL || !pgmoneta_compare_string(end, "Z"))
   {
      goto error;
   }
   started = timegm(&timestamp);
   if (localtime_r(&started, &local_timestamp) == NULL)
   {
      goto error;
   }
   if (strftime(label, size, "%Y%m%d%H%M%S", &local_timestamp) == 0)
   {
      goto error;
   }
   return 0;
error:
   return 1;
}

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

static int
source_file(char* path, struct stat* st)
{
   return lstat(path, st) || !S_ISREG(st->st_mode);
}

static int
tar_part_number(char* name, unsigned int* number, int* compression)
{
   char* digits;
   char* end;
   unsigned long parsed;
   char expected[MAX_PATH];

   if (!pgmoneta_starts_with(name, "part_"))
   {
      goto error;
   }
   digits = name + 5;
   errno = 0;
   parsed = strtoul(digits, &end, 10);
   if (errno || end == digits)
   {
      goto error;
   }
   if (parsed == 0 || parsed > 999999)
   {
      goto error;
   }
   if (!pgmoneta_starts_with(end, ".tar."))
   {
      goto error;
   }
   if (pgmoneta_compare_string(end, ".tar.lz4"))
   {
      *compression = COMPRESSION_CLIENT_LZ4;
   }
   else if (pgmoneta_compare_string(end, ".tar.zst"))
   {
      *compression = COMPRESSION_CLIENT_ZSTD;
   }
   else
   {
      goto error;
   }
   snprintf(expected, sizeof(expected), "part_%03lu%s", parsed, end);
   if (!pgmoneta_compare_string(name, expected))
   {
      goto error;
   }
   *number = (unsigned int)parsed;
   return 0;
error:
   return 1;
}

static int
special_tar(char* name, int* compression, bool* control)
{
   char* extension = strrchr(name, '.');
   if (!extension)
   {
      goto error;
   }
   if (pgmoneta_compare_string(extension, ".lz4"))
   {
      *compression = COMPRESSION_CLIENT_LZ4;
   }
   else if (pgmoneta_compare_string(extension, ".zst"))
   {
      *compression = COMPRESSION_CLIENT_ZSTD;
   }
   else
   {
      goto error;
   }
   if (pgmoneta_compare_string(name, "pg_control.tar.lz4") || pgmoneta_compare_string(name, "pg_control.tar.zst"))
   {
      *control = true;
      return 0;
   }
   if (pgmoneta_compare_string(name, "backup_label.tar.lz4") || pgmoneta_compare_string(name, "backup_label.tar.zst"))
   {
      *control = false;
      return 0;
   }
   goto error;
error:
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
   unsigned int number = 0;
   int current = 0;
   bool control = false;
   struct tar_part* grown = NULL;
   char path[MAX_PATH];
   struct stat st;

   *parts = NULL;
   *count = 0;
   *control_path = NULL;
   *label_path = NULL;
   if (lstat(directory, &st) || !S_ISDIR(st.st_mode) || !(dir = opendir(directory)))
   {
      goto error;
   }
   while ((entry = readdir(dir)) != NULL)
   {
      number = 0;
      current = 0;
      control = false;
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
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
      if (control || pgmoneta_compare_string(entry->d_name, "backup_label.tar.lz4") ||
          pgmoneta_compare_string(entry->d_name, "backup_label.tar.zst"))
      {
         continue;
      }
      grown = realloc(result, (length + 1) * sizeof(*result));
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
      goto error;
   }
   spec = (struct json*)value;
   value = pgmoneta_json_get_typed(spec, "tablespaces", &type);
   if (!value || type != ValueJSON)
   {
      goto error;
   }
   tablespaces = (struct json*)value;
   return tablespaces->type != JSONArray || pgmoneta_json_array_length(tablespaces) != 0;
error:
   return 1;
}

static int
copy_wal_segment(char* repository, char* data, char* workspace, char* name, uint64_t system_id,
                 uint32_t timeline, uint32_t* segment_size)
{
   char source[MAX_PATH];
   char candidate[MAX_PATH];
   char destination[MAX_PATH];
   char staged_wal[MAX_PATH];
   char* suffixes[] = {".lz4", ".zst", ""};
   int compressions[] = {COMPRESSION_CLIENT_LZ4, COMPRESSION_CLIENT_ZSTD, COMPRESSION_NONE};
   int compression = -1;
   int matches = 0;
   struct stat st;
   struct xlog_long_page_header_data header;
   char expected[25];
   FILE* file = NULL;
   bool ok = false;
   uint64_t address = 0;

   for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++)
   {
      if (snprintf(candidate, sizeof(candidate), "%s/wal_005/%s%s", repository, name, suffixes[i]) >= (int)sizeof(candidate))
      {
         goto error;
      }
      if (lstat(candidate, &st) == 0)
      {
         if (!S_ISREG(st.st_mode))
         {
            goto error;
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
         goto error;
      }
   }
   if (matches != 1 ||
       snprintf(destination, sizeof(destination), "%s/%s", workspace, name) >= (int)sizeof(destination))
   {
      goto error;
   }
   if (compression == COMPRESSION_NONE)
   {
      if (pgmoneta_copy_file(source, destination, NULL))
      {
         goto error;
      }
   }
   else if (pgmoneta_extract_file_bounded(source, destination, compression, MAX_WAL_SEGMENT_SIZE))
   {
      goto error;
   }
   if (stat(destination, &st) || !(file = fopen(destination, "rb")))
   {
      goto error;
   }
   ok = fread(&header, sizeof(header), 1, file) == 1;
   fclose(file);
   if (!ok)
   {
      unlink(destination);
      goto error;
   }
   address = header.std.xlp_pageaddr;
   if (header.xlp_sysid != system_id || header.xlp_seg_size != (uint32_t)st.st_size)
   {
      unlink(destination);
      goto error;
   }
   if (header.xlp_seg_size < (1U << 20) || header.xlp_seg_size > (1U << 30))
   {
      unlink(destination);
      goto error;
   }
   if ((header.xlp_seg_size & (header.xlp_seg_size - 1)) || (*segment_size && *segment_size != header.xlp_seg_size))
   {
      unlink(destination);
      goto error;
   }
   snprintf(expected, sizeof(expected), "%08X%08X%08X", timeline,
            (uint32_t)(address >> 32), (uint32_t)address / header.xlp_seg_size);
   if (!pgmoneta_compare_string(expected, name) || address % header.xlp_seg_size)
   {
      unlink(destination);
      goto error;
   }
   if (snprintf(staged_wal, sizeof(staged_wal), "%s/pg_wal/%s", data, name) >= (int)sizeof(staged_wal) ||
       pgmoneta_copy_file(destination, staged_wal, NULL))
   {
      unlink(destination);
      goto error;
   }
   unlink(destination);
   *segment_size = header.xlp_seg_size;
   return 0;
error:
   return 1;
}

static int
fetch_wal(char* repo, char* data, char* workspace, struct json* sentinel, struct backup* backup)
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
   struct xlog_long_page_header_data header;
   FILE* file = NULL;
   bool ok = false;
   uint64_t address = 0;

   if (!wal_name(first) || !wal_name(last))
   {
      goto error;
   }
   if (!start || end <= start)
   {
      goto error;
   }
   if (!system_id || strncmp(first, last, 8))
   {
      goto error;
   }
   if (strcmp(first, last) > 0 || sscanf(first, "%8X", &timeline) != 1)
   {
      goto error;
   }
   if (!timeline)
   {
      goto error;
   }
   if (snprintf(path, sizeof(path), "%s/pg_wal", data) >= (int)sizeof(path) ||
       lstat(path, &st) || !S_ISDIR(st.st_mode))
   {
      goto error;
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
      if (interrupted || copy_wal_segment(repo, data, workspace, name, system_id, timeline, &size) ||
          snprintf(path, sizeof(path), "%s/pg_wal/%s", data, name) >= (int)sizeof(path))
      {
         goto error;
      }
      file = fopen(path, "rb");
      if (!file)
      {
         goto error;
      }
      ok = fread(&header, sizeof(header), 1, file) == 1;
      fclose(file);
      if (!ok)
      {
         goto error;
      }
      address = header.std.xlp_pageaddr;
      if (pgmoneta_compare_string(name, first) && address / size != (start - 1) / size)
      {
         goto error;
      }
      if (address / size == (end - 1) / size)
      {
         return !pgmoneta_compare_string(name, last);
      }
      if (strcmp(name, last) >= 0 || address / size > (end - 1) / size)
      {
         goto error;
      }
      address += size;
      snprintf(name, sizeof(name), "%08X%08X%08X", timeline,
               (uint32_t)(address >> 32), (uint32_t)address / size);
   }
error:
   return 1;
}
static int
write_manifests(char* data, char* directory, struct backup* backup, uint64_t system_id)
{
   char* relative = NULL;
   uint64_t size = 0;
   struct json* file = NULL;
   int version = backup->major_version >= 17 ? 2 : 1;
   struct csv_writer* writer = NULL;
   struct json* manifest = NULL;
   struct json* files = NULL;
   struct json* ranges = NULL;
   char* pg_manifest = pgmoneta_format_and_append(NULL, "%s/backup_manifest", data);
   char* csv = pgmoneta_format_and_append(NULL, "%s/backup.manifest", directory);
   char* paths[] = {data, NULL};
   FTS* tree = NULL;
   FTSENT* item;
   char start[20], end[20];
   int result = 1;

   if (!pg_manifest || !csv)
   {
      goto error;
   }
   if (pgmoneta_json_create(&manifest) || pgmoneta_json_create(&files))
   {
      goto error;
   }
   if (pgmoneta_csv_writer_init(csv, &writer) || !(tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL)))
   {
      goto error;
   }
   while ((errno = 0, item = fts_read(tree)) != NULL)
   {
      if (interrupted)
      {
         goto error;
      }
      if (item->fts_info == FTS_D || item->fts_info == FTS_DP)
      {
         continue;
      }
      if (item->fts_info != FTS_F)
      {
         goto error;
      }
      relative = item->fts_path + strlen(data) + 1;
      size = item->fts_statp->st_size;
      backup->restore_size += size;
      backup->biggest_file_size = MAX(backup->biggest_file_size, size);
      if (pgmoneta_starts_with(relative, "pg_wal/") || pgmoneta_compare_string(relative, "backup_manifest"))
      {
         continue;
      }
      file = NULL;
      if (pgmoneta_get_file_manifest(item->fts_path, relative, item->fts_statp->st_mtime, &file))
      {
         goto error;
      }
      if (pgmoneta_manifest_add_file(files, file, writer, false))
      {
         pgmoneta_json_destroy(file);
         goto error;
      }
   }
   if (errno || pgmoneta_manifest_write_directory_entries(writer, data, ""))
   {
      goto error;
   }
   snprintf(start, sizeof(start), "%X/%X", backup->start_lsn_hi32, backup->start_lsn_lo32);
   snprintf(end, sizeof(end), "%X/%X", backup->end_lsn_hi32, backup->end_lsn_lo32);
   if (pgmoneta_manifest_build_wal_ranges(start, end, backup->start_timeline, backup->end_timeline, NULL, &ranges))
   {
      goto error;
   }
   if (pgmoneta_json_put(manifest, MANIFEST_KEY_WAL_RANGES, (uintptr_t)ranges, ValueJSON))
   {
      goto error;
   }
   ranges = NULL;
   if (pgmoneta_json_put(manifest, MANIFEST_KEY_FILES, (uintptr_t)files, ValueJSON))
   {
      goto error;
   }
   files = NULL;
   if (pgmoneta_json_put(manifest, MANIFEST_KEY_VERSION, version, ValueInt32))
   {
      goto error;
   }
   if (version == 2 && pgmoneta_json_put(manifest, MANIFEST_KEY_SYS_IDENTIFIER, system_id, ValueUInt64))
   {
      goto error;
   }
   result = pgmoneta_write_postgresql_manifest(manifest, pg_manifest);
   goto cleanup;
error:
   result = 1;
cleanup:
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
   free(pg_manifest);
   free(csv);
   return result;
}
