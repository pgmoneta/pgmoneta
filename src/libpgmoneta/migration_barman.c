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
#include <aes.h>
#include <art.h>
#include <compression.h>
#include <csv.h>
#include <info.h>
#include <json.h>
#include <logging.h>
#include <manifest.h>
#include <migration.h>
#include <security.h>
#include <tar.h>
#include <utils.h>
#include <value.h>

// system
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define BARMAN_BACKUP_INFO  "backup.info"
#define BARMAN_NONE         "None"
#define BARMAN_DONE         "DONE"
#define BARMAN_MAX_CHAIN    1024
#define BARMAN_MIN_VERSION  150000
#define BARMAN_MAGIC_LENGTH 16

struct barman_backup_info
{
   char* backup_id;
   char* target_label;
   char* parent_id;
   char* status;
   char* begin_wal;
   char* end_wal;
   char* begin_xlog;
   char* end_xlog;
   char* begin_time;
   char* systemid;
   char* tablespaces;
   char* encryption;
   char* backup_label;
   int version;
   uint64_t size;
   uint64_t cluster_size;
   time_t start_time;
};

struct barman_tar
{
   char* suffix;
   int compression;
};

static const struct barman_tar barman_tars[] = {
   {".tar", COMPRESSION_NONE},
   {".tar.gz", COMPRESSION_CLIENT_GZIP},
   {".tar.bz2", COMPRESSION_CLIENT_BZIP2},
   {".tar.lz4", COMPRESSION_CLIENT_LZ4},
   {".tar.zst", COMPRESSION_CLIENT_ZSTD},
};

static int load_backup_info(char* source_dir, char* backup_id, struct barman_backup_info** info);
static int parse_backup_info(char* path, char* backup_id, struct barman_backup_info** info);
static int validate_backup_info(struct barman_backup_info* info);
static void backup_info_destroy(struct barman_backup_info* info);
static int parse_time(char* value, time_t* t);
static int load_chain(char* source_dir, char* backup_id, struct barman_backup_info*** chain, int* chain_size);
static int check_target_labels(struct barman_backup_info** chain, int chain_size, char* target_data_dir);
static int stage_wal(char* source_wal_dir, char* workspace, char* staging_wal_dir);
static int stage_wal_file(char* source, char* name, char* workspace, char* staging_wal_dir);
static int migrate_backup(struct barman_backup_info* info, struct barman_backup_info* parent, char* source_dir, char* root_workspace, char* target_data_dir, char* staging_wal_dir, struct art* created_backups, struct art* markers);
static int copy_data(char* source_dir, char* target_dir, char* relative);
static int extract_data(char* source_data, char* workspace, char* target_data);
static int write_backup_label(struct barman_backup_info* info, char* target_data);
static int add_manifest_files(char* target_data, char* relative, struct json* pg_files, struct csv_writer* writer, uint64_t* biggest);
static int set_backup_info(struct barman_backup_info* info, struct barman_backup_info* parent, char* target_data, uint64_t biggest, struct backup** backup);

int
pgmoneta_migrate_barman(char* source_data_dir, char* source_wal_dir, char* target_base_dir, char* backup_id, char* server, char* workspace, bool dry_run)
{
   char* target_data_dir = NULL;
   char* target_wal_dir = NULL;
   char* staging_wal_dir = NULL;
   struct barman_backup_info** chain = NULL;
   int chain_size = 0;
   struct art* created_backups = NULL;
   struct art* created_wal = NULL;
   struct art* markers = NULL;
   struct art_iterator* iter = NULL;

   if (pgmoneta_art_create(&created_backups) || pgmoneta_art_create(&created_wal) ||
       pgmoneta_art_create(&markers))
   {
      pgmoneta_log_error("Failed to allocate the migration state");
      goto error;
   }

   pgmoneta_log_info("Start migration from Barman, workspace %s", workspace);
   pgmoneta_migration_target_dirs(target_base_dir, server, &target_data_dir, &target_wal_dir);
   if (target_data_dir == NULL || target_wal_dir == NULL)
   {
      goto error;
   }

   if (load_chain(source_data_dir, backup_id, &chain, &chain_size))
   {
      pgmoneta_log_error("Failed to load backup %s from %s", backup_id, source_data_dir);
      goto error;
   }

   if (check_target_labels(chain, chain_size, target_data_dir))
   {
      goto error;
   }

   if (dry_run)
   {
      pgmoneta_log_info("Dry run: %s and %d parent backup(s) can be migrated to %s", backup_id, chain_size - 1, target_data_dir);
      goto done;
   }

   if (pgmoneta_mkdir(target_data_dir) || pgmoneta_mkdir(target_wal_dir))
   {
      pgmoneta_log_error("Failed to create %s and %s", target_data_dir, target_wal_dir);
      goto error;
   }

   staging_wal_dir = pgmoneta_format_and_append(NULL, "%swal/", workspace);
   if (staging_wal_dir == NULL || pgmoneta_mkdir(staging_wal_dir))
   {
      pgmoneta_log_error("Failed to create the WAL staging directory in %s", workspace);
      goto error;
   }

   if (stage_wal(source_wal_dir, workspace, staging_wal_dir))
   {
      pgmoneta_log_error("Failed to extract WAL from %s", source_wal_dir);
      goto error;
   }

   for (int i = 0; i < chain_size; i++)
   {
      if (migrate_backup(chain[i], i > 0 ? chain[i - 1] : NULL, source_data_dir, workspace,
                         target_data_dir, staging_wal_dir, created_backups, markers))
      {
         pgmoneta_log_error("Failed to migrate backup %s", chain[i]->backup_id);
         goto error;
      }
   }

   if (pgmoneta_migration_publish_wal(staging_wal_dir, target_wal_dir, created_wal))
   {
      pgmoneta_log_error("Failed to migrate WAL to %s", target_wal_dir);
      goto error;
   }

   if (pgmoneta_migration_compress_encrypt_wal(&created_wal))
   {
      pgmoneta_log_error("Failed to compress or encrypt the WAL migrated to %s", target_wal_dir);
      goto error;
   }

   if (pgmoneta_art_iterator_create(markers, &iter))
   {
      goto error;
   }
   while (pgmoneta_art_iterator_next(iter))
   {
      pgmoneta_delete_file(iter->key, NULL);
      if (pgmoneta_exists(iter->key))
      {
         pgmoneta_log_error("Failed to remove %s", iter->key);
         goto error;
      }
   }
   pgmoneta_art_iterator_destroy(iter);
   iter = NULL;

   pgmoneta_log_info("Successfully migrated %s to %s", backup_id, target_data_dir);

done:
   for (int i = 0; i < chain_size; i++)
   {
      backup_info_destroy(chain[i]);
   }
   free(chain);
   free(target_data_dir);
   free(target_wal_dir);
   free(staging_wal_dir);
   pgmoneta_art_destroy(created_backups);
   pgmoneta_art_destroy(created_wal);
   pgmoneta_art_destroy(markers);
   return 0;

error:
   pgmoneta_art_iterator_destroy(iter);
   pgmoneta_migration_delete_created(created_wal, false);
   pgmoneta_migration_delete_created(created_backups, true);
   pgmoneta_migration_delete_created(markers, false);
   for (int i = 0; i < chain_size; i++)
   {
      backup_info_destroy(chain[i]);
   }
   free(chain);
   free(target_data_dir);
   free(target_wal_dir);
   free(staging_wal_dir);
   pgmoneta_art_destroy(created_backups);
   pgmoneta_art_destroy(created_wal);
   pgmoneta_art_destroy(markers);
   return 1;
}

static int
load_chain(char* source_dir, char* backup_id, struct barman_backup_info*** chain, int* chain_size)
{
   struct barman_backup_info** c = NULL;
   struct barman_backup_info* info = NULL;
   char* id = backup_id;
   int size = 0;

   *chain = NULL;
   *chain_size = 0;

   c = calloc(BARMAN_MAX_CHAIN, sizeof(struct barman_backup_info*));
   if (c == NULL)
   {
      goto error;
   }

   while (id != NULL)
   {
      if (size == BARMAN_MAX_CHAIN)
      {
         pgmoneta_log_error("The chain of %s has more than %d backups", backup_id, BARMAN_MAX_CHAIN);
         goto error;
      }

      if (load_backup_info(source_dir, id, &info) || validate_backup_info(info))
      {
         backup_info_destroy(info);
         goto error;
      }

      c[size++] = info;
      id = info->parent_id;
      info = NULL;
   }

   for (int i = 0; i < size / 2; i++)
   {
      struct barman_backup_info* tmp = c[i];
      c[i] = c[size - 1 - i];
      c[size - 1 - i] = tmp;
   }

   *chain = c;
   *chain_size = size;
   return 0;

error:
   for (int i = 0; c != NULL && i < size; i++)
   {
      backup_info_destroy(c[i]);
   }
   free(c);
   return 1;
}

static int
load_backup_info(char* source_dir, char* backup_id, struct barman_backup_info** info)
{
   char* path = NULL;

   *info = NULL;

   path = pgmoneta_format_and_append(NULL, "%s%s/%s", source_dir, backup_id, BARMAN_BACKUP_INFO);
   if (path == NULL)
   {
      goto error;
   }

   /* Newer Barman versions keep it in <server>/meta/ next to base/ */
   if (!pgmoneta_exists(path))
   {
      free(path);
      path = pgmoneta_format_and_append(NULL, "%s../meta/%s-%s", source_dir, backup_id, BARMAN_BACKUP_INFO);
      if (path == NULL)
      {
         goto error;
      }
   }

   if (!pgmoneta_exists(path))
   {
      pgmoneta_log_error("Unable to find the backup.info of %s in %s", backup_id, source_dir);
      goto error;
   }

   if (parse_backup_info(path, backup_id, info))
   {
      pgmoneta_log_error("Failed to parse %s", path);
      goto error;
   }

   free(path);
   return 0;

error:
   free(path);
   return 1;
}

static int
parse_backup_info(char* path, char* backup_id, struct barman_backup_info** info)
{
   FILE* file = NULL;
   char* line = NULL;
   size_t line_size = 0;
   ssize_t length = 0;
   struct barman_backup_info* i = NULL;

   *info = NULL;

   i = calloc(1, sizeof(struct barman_backup_info));
   if (i == NULL || pgmoneta_fopen_secure(path, "r", &file))
   {
      goto error;
   }

   i->backup_id = strdup(backup_id);
   if (i->backup_id == NULL)
   {
      goto error;
   }

   while ((length = getline(&line, &line_size, file)) != -1)
   {
      char* key = line;
      char* value = NULL;
      char** field = NULL;

      while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
      {
         line[--length] = '\0';
      }

      value = strchr(line, '=');
      if (value == NULL)
      {
         continue;
      }
      *value = '\0';
      value++;

      if (pgmoneta_compare_string(value, BARMAN_NONE) || strlen(value) == 0)
      {
         continue;
      }

      if (pgmoneta_compare_string(key, "version"))
      {
         i->version = atoi(value);
      }
      else if (pgmoneta_compare_string(key, "size"))
      {
         i->size = strtoull(value, NULL, 10);
      }
      else if (pgmoneta_compare_string(key, "cluster_size"))
      {
         i->cluster_size = strtoull(value, NULL, 10);
      }
      else if (pgmoneta_compare_string(key, "parent_backup_id"))
      {
         field = &i->parent_id;
      }
      else if (pgmoneta_compare_string(key, "status"))
      {
         field = &i->status;
      }
      else if (pgmoneta_compare_string(key, "begin_wal"))
      {
         field = &i->begin_wal;
      }
      else if (pgmoneta_compare_string(key, "end_wal"))
      {
         field = &i->end_wal;
      }
      else if (pgmoneta_compare_string(key, "begin_xlog"))
      {
         field = &i->begin_xlog;
      }
      else if (pgmoneta_compare_string(key, "end_xlog"))
      {
         field = &i->end_xlog;
      }
      else if (pgmoneta_compare_string(key, "begin_time"))
      {
         field = &i->begin_time;
      }
      else if (pgmoneta_compare_string(key, "systemid"))
      {
         field = &i->systemid;
      }
      else if (pgmoneta_compare_string(key, "tablespaces"))
      {
         field = &i->tablespaces;
      }
      else if (pgmoneta_compare_string(key, "encryption"))
      {
         field = &i->encryption;
      }
      else if (pgmoneta_compare_string(key, "backup_label"))
      {
         field = &i->backup_label;
      }

      if (field != NULL)
      {
         free(*field);
         *field = strdup(value);
         if (*field == NULL)
         {
            goto error;
         }
      }
   }

   free(line);
   fclose(file);
   *info = i;
   return 0;

error:
   free(line);
   if (file != NULL)
   {
      fclose(file);
   }
   backup_info_destroy(i);
   return 1;
}

static int
validate_backup_info(struct barman_backup_info* info)
{
   if (info->status == NULL || !pgmoneta_compare_string(info->status, BARMAN_DONE))
   {
      pgmoneta_log_error("Backup %s has status %s, only DONE backups can be migrated", info->backup_id,
                         info->status != NULL ? info->status : BARMAN_NONE);
      goto error;
   }
   if (info->encryption != NULL)
   {
      pgmoneta_log_error("Backup %s is encrypted with %s, which is not supported", info->backup_id, info->encryption);
      goto error;
   }
   if (info->tablespaces != NULL)
   {
      pgmoneta_log_error("Backup %s has tablespaces, which are not supported", info->backup_id);
      goto error;
   }
   if (info->version < BARMAN_MIN_VERSION)
   {
      pgmoneta_log_error("Backup %s is of PostgreSQL version %d, below 15", info->backup_id, info->version);
      goto error;
   }
   if (!pgmoneta_is_wal_file(info->begin_wal) || !pgmoneta_is_wal_file(info->end_wal))
   {
      pgmoneta_log_error("Backup %s has no valid begin_wal or end_wal", info->backup_id);
      goto error;
   }
   if (info->begin_xlog == NULL || info->end_xlog == NULL || info->systemid == NULL)
   {
      pgmoneta_log_error("Backup %s has no begin_xlog, end_xlog or systemid", info->backup_id);
      goto error;
   }
   if (parse_time(info->begin_time, &info->start_time))
   {
      pgmoneta_log_error("Backup %s has no valid begin_time", info->backup_id);
      goto error;
   }

   info->target_label = pgmoneta_migration_label(info->start_time);
   if (info->target_label == NULL)
   {
      goto error;
   }

   return 0;

error:
   return 1;
}

static void
backup_info_destroy(struct barman_backup_info* info)
{
   if (info == NULL)
   {
      return;
   }

   free(info->backup_id);
   free(info->target_label);
   free(info->parent_id);
   free(info->status);
   free(info->begin_wal);
   free(info->end_wal);
   free(info->begin_xlog);
   free(info->end_xlog);
   free(info->begin_time);
   free(info->systemid);
   free(info->tablespaces);
   free(info->encryption);
   free(info->backup_label);
   free(info);
}

static int64_t
days_from_civil(int64_t y, int m, int d)
{
   y -= m <= 2;
   int64_t era = (y >= 0 ? y : y - 399) / 400;
   int64_t yoe = y - era * 400;
   int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
   int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

   return era * 146097 + doe - 719468;
}

static int
parse_time(char* value, time_t* t)
{
   int year, month, day, hour, minute, second;
   int consumed = 0;
   int tz_hour = 0;
   int tz_minute = 0;
   char* p = NULL;
   struct tm tm;

   if (value == NULL ||
       sscanf(value, "%d-%d-%d %d:%d:%d%n", &year, &month, &day, &hour, &minute, &second, &consumed) != 6)
   {
      return 1;
   }

   p = value + consumed;
   if (*p == '.')
   {
      p++;
      while (isdigit((unsigned char)*p))
      {
         p++;
      }
   }

   if (*p == '+' || *p == '-')
   {
      int sign = *p == '-' ? -1 : 1;

      if (sscanf(p + 1, "%d:%d", &tz_hour, &tz_minute) != 2)
      {
         return 1;
      }

      *t = (time_t)(days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second -
                    sign * (tz_hour * 3600 + tz_minute * 60));
      return 0;
   }

   memset(&tm, 0, sizeof(tm));
   tm.tm_year = year - 1900;
   tm.tm_mon = month - 1;
   tm.tm_mday = day;
   tm.tm_hour = hour;
   tm.tm_min = minute;
   tm.tm_sec = second;
   tm.tm_isdst = -1;
   *t = mktime(&tm);

   return *t == (time_t)-1 ? 1 : 0;
}

static int
check_target_labels(struct barman_backup_info** chain, int chain_size, char* target_data_dir)
{
   char* path = NULL;
   char* marker = NULL;

   for (int i = 0; i < chain_size; i++)
   {
      for (int j = 0; j < i; j++)
      {
         if (pgmoneta_compare_string(chain[i]->target_label, chain[j]->target_label))
         {
            pgmoneta_log_error("Backups %s and %s would both get label %s", chain[j]->backup_id, chain[i]->backup_id, chain[i]->target_label);
            goto error;
         }
      }

      path = pgmoneta_format_and_append(NULL, "%s%s", target_data_dir, chain[i]->target_label);
      marker = pgmoneta_format_and_append(NULL, "%s%s%s", target_data_dir, chain[i]->target_label, BACKUP_INCOMPLETE_SUFFIX);
      if (path == NULL || marker == NULL)
      {
         goto error;
      }

      if (pgmoneta_exists(path) || pgmoneta_exists(marker))
      {
         pgmoneta_log_error("Backup %s already exists in %s, so %s can't be migrated", chain[i]->target_label, target_data_dir, chain[i]->backup_id);
         goto error;
      }

      free(path);
      free(marker);
      path = NULL;
      marker = NULL;
   }

   return 0;

error:
   free(path);
   free(marker);
   return 1;
}

static bool
is_hash_dir(char* name)
{
   if (strlen(name) != 16)
   {
      return false;
   }
   for (int i = 0; i < 16; i++)
   {
      if (!isxdigit((unsigned char)name[i]))
      {
         return false;
      }
   }
   return true;
}

static int
stage_wal(char* source_wal_dir, char* workspace, char* staging_wal_dir)
{
   DIR* dir = NULL;
   DIR* sub = NULL;
   struct dirent* entry = NULL;
   struct dirent* file = NULL;
   char* path = NULL;
   char* file_path = NULL;

   dir = opendir(source_wal_dir);
   if (dir == NULL)
   {
      pgmoneta_log_error("Failed to open the WAL directory %s", source_wal_dir);
      goto error;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      path = pgmoneta_format_and_append(NULL, "%s%s", source_wal_dir, entry->d_name);
      if (path == NULL)
      {
         goto error;
      }

      if (is_hash_dir(entry->d_name) && pgmoneta_is_directory(path))
      {
         sub = opendir(path);
         if (sub == NULL)
         {
            pgmoneta_log_error("Failed to open the WAL directory %s", path);
            goto error;
         }

         while ((file = readdir(sub)) != NULL)
         {
            if (!pgmoneta_is_wal_file(file->d_name))
            {
               continue;
            }

            file_path = pgmoneta_format_and_append(NULL, "%s/%s", path, file->d_name);
            if (file_path == NULL || stage_wal_file(file_path, file->d_name, workspace, staging_wal_dir))
            {
               goto error;
            }
            free(file_path);
            file_path = NULL;
         }

         closedir(sub);
         sub = NULL;
      }
      else if (strlen(entry->d_name) == 16 && pgmoneta_ends_with(entry->d_name, ".history") &&
               pgmoneta_is_file(path))
      {
         if (stage_wal_file(path, entry->d_name, workspace, staging_wal_dir))
         {
            goto error;
         }
      }

      free(path);
      path = NULL;
   }

   closedir(dir);
   return 0;

error:
   free(path);
   free(file_path);
   if (sub != NULL)
   {
      closedir(sub);
   }
   if (dir != NULL)
   {
      closedir(dir);
   }
   return 1;
}

static int
stage_wal_file(char* source, char* name, char* workspace, char* staging_wal_dir)
{
   unsigned char magic[BARMAN_MAGIC_LENGTH];
   size_t nread = 0;
   FILE* file = NULL;
   int compression = COMPRESSION_NONE;
   char* suffix = NULL;
   char* compressed = NULL;
   char* target = NULL;

   memset(magic, 0, sizeof(magic));
   if (pgmoneta_fopen_secure(source, "rb", &file))
   {
      pgmoneta_log_error("Failed to open %s", source);
      goto error;
   }
   nread = fread(magic, 1, sizeof(magic), file);
   fclose(file);
   file = NULL;

   if (nread >= 2 && magic[0] == 0x1f && magic[1] == 0x8b)
   {
      compression = COMPRESSION_CLIENT_GZIP;
      suffix = ".gz";
   }
   else if (nread >= 3 && memcmp(magic, "BZh", 3) == 0)
   {
      compression = COMPRESSION_CLIENT_BZIP2;
      suffix = ".bz2";
   }
   else if (nread >= 4 && magic[0] == 0x28 && magic[1] == 0xb5 && magic[2] == 0x2f && magic[3] == 0xfd)
   {
      compression = COMPRESSION_CLIENT_ZSTD;
      suffix = ".zstd";
   }
   else if (nread >= 4 && magic[0] == 0x04 && magic[1] == 0x22 && magic[2] == 0x4d && magic[3] == 0x18)
   {
      compression = COMPRESSION_CLIENT_LZ4;
      suffix = ".lz4";
   }
   else if (nread >= 6 && memcmp(magic, "\xfd"
                                        "7zXZ\0",
                                 6) == 0)
   {
      pgmoneta_log_error("%s is compressed with xz, which is not supported", source);
      goto error;
   }
   else if (nread >= 10 && memcmp(magic, "\xff\x06\x00\x00sNaPpY", 10) == 0)
   {
      pgmoneta_log_error("%s is compressed with snappy, which is not supported", source);
      goto error;
   }
   else if ((nread >= 14 && memcmp(magic, "-----BEGIN PGP", 14) == 0) || (nread > 0 && (magic[0] & 0x80)))
   {
      pgmoneta_log_error("%s is encrypted or in an unknown format, which is not supported", source);
      goto error;
   }

   target = pgmoneta_format_and_append(NULL, "%s%s", staging_wal_dir, name);
   if (target == NULL)
   {
      goto error;
   }

   if (compression == COMPRESSION_NONE)
   {
      if (pgmoneta_copy_file(source, target, NULL))
      {
         pgmoneta_log_error("Failed to copy %s to %s", source, target);
         goto error;
      }
   }
   else
   {
      /* The decompressors go by the file suffix, which Barman doesn't use */
      compressed = pgmoneta_format_and_append(NULL, "%s%s%s", workspace, name, suffix);
      if (compressed == NULL || pgmoneta_copy_file(source, compressed, NULL))
      {
         pgmoneta_log_error("Failed to copy %s to the workspace", source);
         goto error;
      }
      if (pgmoneta_decompress_file(compressed, target, compression, NULL))
      {
         pgmoneta_log_error("Failed to decompress %s", source);
         goto error;
      }
      if (pgmoneta_exists(compressed))
      {
         pgmoneta_delete_file(compressed, NULL);
      }
   }

   free(compressed);
   free(target);
   return 0;

error:
   if (file != NULL)
   {
      fclose(file);
   }
   if (compressed != NULL && pgmoneta_exists(compressed))
   {
      pgmoneta_delete_file(compressed, NULL);
   }
   free(compressed);
   free(target);
   return 1;
}

static int
migrate_backup(struct barman_backup_info* info, struct barman_backup_info* parent, char* source_dir, char* root_workspace, char* target_data_dir, char* staging_wal_dir, struct art* created_backups, struct art* markers)
{
   char* marker = NULL;
   char* source_data = NULL;
   char* workspace = NULL;
   char* target_backup = NULL;
   char* target_data = NULL;
   char* manifest_path = NULL;
   FILE* marker_file = NULL;
   uint32_t start_tli = 0;
   uint32_t stop_tli = 0;
   uint64_t biggest = 0;
   uint64_t system_id = 0;
   struct json* pg_manifest = NULL;
   struct json* pg_files = NULL;
   struct csv_writer* writer = NULL;
   struct backup* backup = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;

   source_data = pgmoneta_format_and_append(NULL, "%s%s/data/", source_dir, info->backup_id);
   workspace = pgmoneta_format_and_append(NULL, "%s%s/", root_workspace, info->backup_id);
   target_backup = pgmoneta_format_and_append(NULL, "%s%s/", target_data_dir, info->target_label);
   target_data = pgmoneta_format_and_append(NULL, "%s%s/data/", target_data_dir, info->target_label);
   manifest_path = pgmoneta_format_and_append(NULL, "%s%s/backup.manifest", target_data_dir, info->target_label);
   marker = pgmoneta_format_and_append(NULL, "%s%s%s", target_data_dir, info->target_label, BACKUP_INCOMPLETE_SUFFIX);
   if (source_data == NULL || workspace == NULL || target_backup == NULL || target_data == NULL ||
       manifest_path == NULL || marker == NULL)
   {
      goto error;
   }

   printf("Migrating backup %s from %s to %s\n", info->backup_id, source_data, target_backup);
   pgmoneta_log_info("Start to migrate backup %s from %s to %s", info->backup_id, source_data, target_backup);

   if (pgmoneta_migration_timeline(info->begin_wal, &start_tli) ||
       pgmoneta_migration_timeline(info->end_wal, &stop_tli))
   {
      goto error;
   }

   if (pgmoneta_mkdir(workspace))
   {
      pgmoneta_log_error("Failed to create workspace directory %s", workspace);
      goto error;
   }

   if (pgmoneta_art_insert(markers, marker, (uintptr_t)true, ValueBool) ||
       pgmoneta_fopen_secure(marker, "w", &marker_file))
   {
      pgmoneta_log_error("Failed to mark %s as incomplete", target_backup);
      goto error;
   }
   fclose(marker_file);
   marker_file = NULL;

   if (pgmoneta_art_insert(created_backups, target_backup, (uintptr_t)true, ValueBool) ||
       pgmoneta_mkdir(target_data))
   {
      pgmoneta_log_error("Failed to create backup directory %s", target_backup);
      goto error;
   }

   if (extract_data(source_data, workspace, target_data))
   {
      pgmoneta_log_error("Failed to copy the data of %s", info->backup_id);
      goto error;
   }

   if (write_backup_label(info, target_data))
   {
      goto error;
   }

   if (pgmoneta_json_create(&pg_manifest) || pgmoneta_json_create(&pg_files))
   {
      goto error;
   }

   if (pgmoneta_csv_writer_init(manifest_path, &writer))
   {
      pgmoneta_log_error("Could not create csv writer for %s", manifest_path);
      goto error;
   }

   if (add_manifest_files(target_data, "", pg_files, writer, &biggest))
   {
      pgmoneta_log_error("Failed to build the manifest of %s", target_data);
      goto error;
   }

   if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_FILES, (uintptr_t)pg_files, ValueJSON))
   {
      goto error;
   }
   pg_files = NULL;

   if (pgmoneta_manifest_write_directory_entries(writer, target_data, ""))
   {
      pgmoneta_log_error("Could not record directory layout in %s", target_data);
      goto error;
   }

   system_id = strtoull(info->systemid, NULL, 10);
   if (pgmoneta_migration_manifest_info((uint64_t)(info->version / 10000), system_id, pg_manifest))
   {
      goto error;
   }

   if (pgmoneta_migration_pg_wal(start_tli, stop_tli, staging_wal_dir, target_data, info->begin_wal,
                                 info->end_wal, info->begin_xlog, info->end_xlog, pg_manifest))
   {
      pgmoneta_log_error("Failed to copy WAL to %spg_wal/", target_data);
      goto error;
   }

   if (pgmoneta_migration_write_manifest(target_data, pg_manifest))
   {
      goto error;
   }

   if (set_backup_info(info, parent, target_data, biggest, &backup))
   {
      pgmoneta_log_error("Failed to set backup info of %s", target_backup);
      goto error;
   }

   if (conf->compression_type != COMPRESSION_NONE &&
       pgmoneta_compress_directory(-1, target_data, conf->compression_type, NULL, NULL))
   {
      pgmoneta_log_error("Failed to compress data directory %s", target_data);
      goto error;
   }

   if (conf->common.encryption != ENCRYPTION_NONE &&
       pgmoneta_encrypt_directory(-1, target_data, NULL, NULL))
   {
      pgmoneta_log_error("Failed to encrypt data directory %s", target_data);
      goto error;
   }

   backup->backup_size = pgmoneta_directory_size(target_backup);
   if (pgmoneta_save_info(target_data_dir, backup))
   {
      pgmoneta_log_error("Failed to write backup info to %s%s/backup.info", target_data_dir, backup->label);
      goto error;
   }

   pgmoneta_delete_directory(workspace);

   pgmoneta_csv_writer_destroy(writer);
   pgmoneta_json_destroy(pg_manifest);
   free(backup);
   free(source_data);
   free(workspace);
   free(target_backup);
   free(target_data);
   free(manifest_path);
   free(marker);
   return 0;

error:
   if (marker_file != NULL)
   {
      fclose(marker_file);
   }
   pgmoneta_csv_writer_destroy(writer);
   pgmoneta_json_destroy(pg_files);
   pgmoneta_json_destroy(pg_manifest);
   free(backup);
   free(source_data);
   free(workspace);
   free(target_backup);
   free(target_data);
   free(manifest_path);
   free(marker);
   return 1;
}

static int
extract_data(char* source_data, char* workspace, char* target_data)
{
   char* tar = NULL;
   char* staged = NULL;
   char* plain = NULL;
   const struct barman_tar* found = NULL;
   char* manifest = NULL;

   for (size_t i = 0; i < sizeof(barman_tars) / sizeof(barman_tars[0]) && found == NULL; i++)
   {
      tar = pgmoneta_format_and_append(NULL, "%sbase%s", source_data, barman_tars[i].suffix);
      if (tar == NULL)
      {
         goto error;
      }
      if (pgmoneta_is_file(tar))
      {
         found = &barman_tars[i];
      }
      else
      {
         free(tar);
         tar = NULL;
      }
   }

   if (found == NULL)
   {
      if (!pgmoneta_is_directory(source_data))
      {
         pgmoneta_log_error("Unable to find the data of the backup in %s", source_data);
         goto error;
      }
      if (copy_data(source_data, target_data, ""))
      {
         goto error;
      }
   }
   else
   {
      plain = pgmoneta_format_and_append(NULL, "%sbase.tar", workspace);
      if (plain == NULL)
      {
         goto error;
      }

      if (found->compression == COMPRESSION_NONE)
      {
         if (pgmoneta_copy_file(tar, plain, NULL))
         {
            goto error;
         }
      }
      else
      {
         staged = pgmoneta_format_and_append(NULL, "%sbase%s", workspace, found->suffix);
         if (staged == NULL || pgmoneta_copy_file(tar, staged, NULL) ||
             pgmoneta_decompress_file(staged, plain, found->compression, NULL))
         {
            pgmoneta_log_error("Failed to decompress %s", tar);
            goto error;
         }
      }

      if (pgmoneta_untar(plain, target_data))
      {
         pgmoneta_log_error("Failed to extract %s", tar);
         goto error;
      }

      pgmoneta_delete_file(plain, NULL);

      manifest = pgmoneta_format_and_append(NULL, "%sbackup_manifest", target_data);
      if (manifest == NULL)
      {
         goto error;
      }
      if (pgmoneta_exists(manifest))
      {
         pgmoneta_delete_file(manifest, NULL);
      }
   }

   free(tar);
   free(staged);
   free(plain);
   free(manifest);
   return 0;

error:
   free(tar);
   free(staged);
   free(plain);
   free(manifest);
   return 1;
}

static int
copy_data(char* source_dir, char* target_dir, char* relative)
{
   DIR* dir = NULL;
   struct dirent* entry = NULL;
   char* from = NULL;
   char* to = NULL;
   char* rel = NULL;
   struct stat st;

   from = pgmoneta_format_and_append(NULL, "%s%s", source_dir, relative);
   if (from == NULL)
   {
      goto error;
   }

   dir = opendir(from);
   if (dir == NULL)
   {
      pgmoneta_log_error("Failed to open %s", from);
      goto error;
   }
   free(from);
   from = NULL;

   while ((entry = readdir(dir)) != NULL)
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      /* Rebuilt for the migrated backup */
      if (strlen(relative) == 0 && pgmoneta_compare_string(entry->d_name, "backup_manifest"))
      {
         continue;
      }

      rel = pgmoneta_format_and_append(NULL, "%s%s", relative, entry->d_name);
      from = pgmoneta_format_and_append(NULL, "%s%s", source_dir, rel);
      to = pgmoneta_format_and_append(NULL, "%s%s", target_dir, rel);
      if (rel == NULL || from == NULL || to == NULL || lstat(from, &st))
      {
         goto error;
      }

      if (S_ISDIR(st.st_mode))
      {
         if (pgmoneta_mkdir(to))
         {
            pgmoneta_log_error("Failed to create %s", to);
            goto error;
         }

         /* The WAL of the backup comes from the archive */
         if (!pgmoneta_compare_string(rel, "pg_wal"))
         {
            rel = pgmoneta_append(rel, "/");
            if (rel == NULL || copy_data(source_dir, target_dir, rel))
            {
               goto error;
            }
         }
      }
      else if (S_ISREG(st.st_mode))
      {
         if (pgmoneta_copy_file(from, to, NULL))
         {
            pgmoneta_log_error("Failed to copy %s to %s", from, to);
            goto error;
         }
      }
      else
      {
         pgmoneta_log_error("%s is not a regular file or directory, which is not supported", from);
         goto error;
      }

      free(rel);
      free(from);
      free(to);
      rel = NULL;
      from = NULL;
      to = NULL;
   }

   closedir(dir);
   return 0;

error:
   if (dir != NULL)
   {
      closedir(dir);
   }
   free(rel);
   free(from);
   free(to);
   return 1;
}

static int
write_backup_label(struct barman_backup_info* info, char* target_data)
{
   char* path = NULL;
   char* label = NULL;
   char* v = NULL;
   size_t length = 0;
   size_t n = 0;
   FILE* file = NULL;

   path = pgmoneta_format_and_append(NULL, "%sbackup_label", target_data);
   if (path == NULL)
   {
      goto error;
   }

   if (pgmoneta_exists(path))
   {
      free(path);
      return 0;
   }

   if (info->backup_label == NULL)
   {
      pgmoneta_log_error("Backup %s has no backup_label", info->backup_id);
      goto error;
   }

   /* backup_label is stored as a Python string literal, b'...' or '...' */
   v = info->backup_label;
   if (*v == 'b')
   {
      v++;
   }
   length = strlen(v);
   if (length < 2 || (v[0] != '\'' && v[0] != '"') || v[length - 1] != v[0])
   {
      pgmoneta_log_error("Unable to read the backup_label of %s", info->backup_id);
      goto error;
   }

   label = calloc(1, length);
   if (label == NULL)
   {
      goto error;
   }

   for (size_t i = 1; i < length - 1; i++)
   {
      if (v[i] == '\\' && i + 1 < length - 1)
      {
         i++;
         switch (v[i])
         {
            case 'n':
               label[n++] = '\n';
               break;
            case 't':
               label[n++] = '\t';
               break;
            default:
               label[n++] = v[i];
               break;
         }
      }
      else
      {
         label[n++] = v[i];
      }
   }

   if (pgmoneta_fopen_secure(path, "w", &file) || fwrite(label, 1, n, file) != n)
   {
      pgmoneta_log_error("Failed to write %s", path);
      goto error;
   }

   fclose(file);
   free(label);
   free(path);
   return 0;

error:
   if (file != NULL)
   {
      fclose(file);
   }
   free(label);
   free(path);
   return 1;
}

static int
add_manifest_files(char* target_data, char* relative, struct json* pg_files, struct csv_writer* writer, uint64_t* biggest)
{
   DIR* dir = NULL;
   struct dirent* entry = NULL;
   char* path = NULL;
   char* rel = NULL;
   struct json* pg_file = NULL;
   char* row[MANIFEST_COLUMN_COUNT];
   struct stat st;

   path = pgmoneta_format_and_append(NULL, "%s%s", target_data, relative);
   if (path == NULL)
   {
      goto error;
   }

   dir = opendir(path);
   if (dir == NULL)
   {
      goto error;
   }
   free(path);
   path = NULL;

   while ((entry = readdir(dir)) != NULL)
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      rel = pgmoneta_format_and_append(NULL, "%s%s", relative, entry->d_name);
      path = pgmoneta_format_and_append(NULL, "%s%s", target_data, rel);
      if (rel == NULL || path == NULL || lstat(path, &st))
      {
         goto error;
      }

      if (S_ISDIR(st.st_mode))
      {
         if (!pgmoneta_compare_string(rel, "pg_wal"))
         {
            rel = pgmoneta_append(rel, "/");
            if (rel == NULL || add_manifest_files(target_data, rel, pg_files, writer, biggest))
            {
               goto error;
            }
         }
      }
      else if (S_ISREG(st.st_mode))
      {
         if (pgmoneta_get_file_manifest(path, rel, st.st_mtime, &pg_file))
         {
            pgmoneta_log_error("Failed to get manifest of file %s", path);
            goto error;
         }

         row[MANIFEST_PATH_INDEX] = rel;
         row[MANIFEST_CHECKSUM_INDEX] = (char*)pgmoneta_json_get(pg_file, MANIFEST_FILE_KEY_CHECKSUM);
         if (pgmoneta_csv_write(writer, MANIFEST_COLUMN_COUNT, row))
         {
            goto error;
         }

         if (pgmoneta_json_append(pg_files, (uintptr_t)pg_file, ValueJSON))
         {
            goto error;
         }
         pg_file = NULL;

         if ((uint64_t)st.st_size > *biggest)
         {
            *biggest = (uint64_t)st.st_size;
         }
      }

      free(rel);
      free(path);
      rel = NULL;
      path = NULL;
   }

   closedir(dir);
   return 0;

error:
   if (dir != NULL)
   {
      closedir(dir);
   }
   pgmoneta_json_destroy(pg_file);
   free(rel);
   free(path);
   return 1;
}

static int
set_backup_info(struct barman_backup_info* info, struct barman_backup_info* parent, char* target_data, uint64_t biggest, struct backup** backup)
{
   struct backup* bck = NULL;
   char* wal = NULL;
   char* checkpoint = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;
   *backup = NULL;

   bck = calloc(1, sizeof(struct backup));
   if (bck == NULL)
   {
      goto error;
   }

   bck->valid = VALID_TRUE;
   bck->number_of_tablespaces = 0;
   bck->compression = conf->compression_type;
   bck->encryption = conf->common.encryption;
   pgmoneta_snprintf(bck->label, sizeof(bck->label), "%s", info->target_label);

   if (pgmoneta_read_wal(target_data, &wal) || wal == NULL)
   {
      pgmoneta_log_error("Failed to get the WAL from %spg_wal/", target_data);
      goto error;
   }
   pgmoneta_snprintf(bck->wal, sizeof(bck->wal), "%s", wal);

   bck->restore_size = info->cluster_size > 0 ? info->cluster_size : info->size;
   bck->biggest_file_size = biggest;
   bck->major_version = info->version / 10000;
   bck->minor_version = info->version % 100;
   bck->keep = false;

   if (sscanf(info->begin_xlog, "%X/%X", &bck->start_lsn_hi32, &bck->start_lsn_lo32) != 2 ||
       sscanf(info->end_xlog, "%X/%X", &bck->end_lsn_hi32, &bck->end_lsn_lo32) != 2)
   {
      pgmoneta_log_error("Backup %s has an invalid begin_xlog or end_xlog", info->backup_id);
      goto error;
   }

   if (info->backup_label != NULL && (checkpoint = strstr(info->backup_label, "CHECKPOINT LOCATION: ")) != NULL)
   {
      sscanf(checkpoint + strlen("CHECKPOINT LOCATION: "), "%X/%X", &bck->checkpoint_lsn_hi32, &bck->checkpoint_lsn_lo32);
   }

   if (pgmoneta_migration_timeline(info->begin_wal, &bck->start_timeline) ||
       pgmoneta_migration_timeline(info->end_wal, &bck->end_timeline))
   {
      goto error;
   }

   if (parent != NULL)
   {
      bck->type = TYPE_INCREMENTAL;
      pgmoneta_snprintf(bck->parent_label, sizeof(bck->parent_label), "%s", parent->target_label);
   }
   else
   {
      bck->type = TYPE_FULL;
   }

   *backup = bck;
   free(wal);
   return 0;

error:
   free(bck);
   free(wal);
   return 1;
}
