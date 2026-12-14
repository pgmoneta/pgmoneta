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
#include <backup.h>
#include <compression.h>
#include <info.h>
#include <json.h>
#include <link.h>
#include <logging.h>
#include <manifest.h>
#include <migration.h>
#include <security.h>
#include <utils.h>
#include <value.h>

// system
#include <assert.h>
#include <bzlib.h>
#include <csv.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <libgen.h>
#include <lz4frame.h>
#include <stdio.h>
#include <time.h>
#include <zlib.h>
#include <zstd.h>

#define PGBACKREST_BACKUP_INFO      "backup.info"
#define PGBACKREST_BACKUP_MANIFEST  "backup.manifest"
#define CBC_DIGEST_DEFAULT          "sha1"
#define BACKUP_ID_SIZE              15
#define PG_DATA_PREFIX_LEN          strlen("pg_data/")
#define PGBACKREST_FILE_REFERENCE   "reference"
#define PGBACKREST_PASSWORD_KEY     "cipher-pass"
#define PGBACKREST_WAL_CHECKSUM_LEN 40
#define PG_WAL_DIR                  "pg_wal/"
#define HISTORY_SUFFIX              ".history"
#define PGBACKREST_BLOCK_INCR_EXT   ".pgbi"
#define PGBACKREST_BLOCK_SIZE_UNIT  8192
#define PGBACKREST_CHECKSUM_SIZE    6

struct pgbackrest_backup_info
{
   char* lsn_start;
   char* lsn_stop;
   char* archive_start;
   char* archive_stop;
   char* backup_id;
   char* target_backup_id;
   char** backup_chain; // from oldest to newest
   int backup_chain_size;
   char* backup_parent;
   size_t restore_size;
   time_t start_time;
   int type;
};

struct pgbackrest_manifest
{
   int compression;
   char* backup_password;
   uint64_t db_system_id;
   uint64_t db_version;
   bool bundle_raw;
   char** references;
   int number_of_references;
   struct art* files;
   struct art* directories;
};

struct manifest_files
{
   struct json* files; // manifest entries of one migrated backup
   struct art* index;  // path to entry in files, built on first lookup
};

struct block_map_item
{
   unsigned int reference;
   uint64_t super_block_size;
   uint64_t bundle_id;
   uint64_t offset;
   uint64_t size;
   uint64_t block;
};

struct timeline_history
{
   uint32_t tli;
   // max lsn is FFFFFFFF/FFFFFFFF which takes 17 bytes
   char lsn[18];
};

static int load_backup_info(char* source_dir, char* workspace, char** password, struct art** backups);
static int load_archive_password(char* source_wal_dir, char* workspace_dir, char** password);
static void build_target_dir(char* source_dir, char* server, char** target_data_dir, char** target_wal_dir);
static int check_target_labels(struct art* backups, struct pgbackrest_backup_info* bck, char* target_data_dir);
static int get_existing_wal(char* target_wal_dir, struct art** existing);
static int publish_wal(char* staging_wal_dir, char* target_wal_dir, struct art* created_wal);
static int compress_encrypt_wal(struct art** created_wal);
static void delete_created(struct art* created, bool directories);

static int parse_pgbackrest_backup_info(char* path, char** password, struct art** backups);
static int insert_pgbackrest_backup_info(char* backup_id, struct pgbackrest_backup_info* backup, struct art* backups);
static int pgbackrest_backup_info_validate(struct pgbackrest_backup_info* bck);
static int pgbackrest_backup_info_create(char* backup_id, struct json* info, struct pgbackrest_backup_info** backup);
static void pgbackrest_backup_info_destroy(struct pgbackrest_backup_info* backup);
static void pgbackrest_backup_info_destroy_cb(uintptr_t data);
static char* get_target_backup_id(time_t start_time);
static int migrate_pgbackrest_backup(struct art* manifests, struct pgbackrest_backup_info* prev_backup_info, struct pgbackrest_backup_info* backup_info, char* password, char* root_workspace, char* source_dir, char* target_data_dir, char* target_wal_dir, struct art* created_backups, struct art* markers);
static int pgbackrest_manifest_create(struct pgbackrest_manifest** manifest);
static void pgbackrest_manifest_destroy(struct pgbackrest_manifest* manifest);
static int pgbackrest_manifest_validate(struct pgbackrest_manifest* manifest);
static int load_pgbackrest_manifest(char* password, char* source_backup_path, char* workspace, struct pgbackrest_manifest** manifest);
static int parse_pgbackrest_manifest(char* path, struct pgbackrest_manifest** manifest);
static int migrate_pgbackrest_file(struct art* manifests, struct pgbackrest_backup_info* backup_info, struct pgbackrest_manifest* manifest, struct json* pg_manifest, char* target_data_dir, char* relative_path, char* source_dir, char* source_root_dir, char* target_root_dir, char* workspace_root_dir, struct csv_writer* writer);
static int parse_references(char* value, struct pgbackrest_manifest* manifest);
static int read_repo_range(char* path, uint64_t offset, uint64_t size, unsigned char** data);
static int decrypt_repo_data(struct pgbackrest_manifest* manifest, bool raw, unsigned char* in, size_t in_size, unsigned char** out, size_t* out_size);
static int decompress_buffer(int compression, unsigned char* in, size_t in_size, unsigned char* out, size_t out_size);
static int decode_repo_data(struct pgbackrest_manifest* manifest, bool raw, unsigned char* in, size_t in_size, size_t out_size, unsigned char** out);
static int extract_bundled_file(struct pgbackrest_manifest* manifest, char* source_dir, char* label, struct json* file_info, char* target_file_path);
static int read_varint(unsigned char* buffer, size_t size, size_t* pos, uint64_t* value);
static int read_block_map(unsigned char* map, size_t map_size, size_t block_size, size_t checksum_size, struct block_map_item** items, size_t* number_of_items);
static int restore_block_incremental_file(struct pgbackrest_manifest* manifest, char* source_dir, char* label, char* relative_path, struct json* file_info, char* target_file_path);
static int create_target_directory(char* target_backup_data_path, char* relative_dir);
static int create_file_directory(char* target_root_dir, char* workspace_root_dir, char* relative_path);
static int create_file_placeholder(char* target_path);
static int migrate_wal_segments(char* workspace, char* source_dir, char* target_dir);
static int extract_wal_segments(char* password, char* source_dir, char* target_dir, char* workspace);
static int extract_wal_history(char* password, char* source_history, char* history_name, char* target_dir);
static bool is_wal_dir(char* dir);
static int decrypt_or_copy(char* password, char* from, char* to);
static int extract_wal_file_info(char* file_name, char** seg_name, int* compression);
static int pgbackrest_handle_pg_wal(uint32_t start_tli, uint32_t stop_tli, char* wal_dir, char* target_backup_data_path, char* wal_start, char* wal_stop, char* lsn_start, char* lsn_stop, struct json* pg_manifest);
static int write_backup_manifest(char* target_backup_data_path, struct json* pg_manifest);
static int set_backup_info(char* target_backup_data_path, struct pgbackrest_backup_info* backup_info, struct pgbackrest_manifest* manifest, struct backup** backup);
static int get_current_timeline(char* wal_name, uint32_t* tli);
static int check_wal_complete(uint32_t start_tli, uint32_t stop_tli, char* target_backup_data_path, char* wal_start, char* wal_stop);
static int build_wal_ranges(char* lsn_start, char* lsn_stop, uint32_t start_tli, uint32_t stop_tli, char* history_path, struct json** wal_ranges);
static int read_history(char* history_path, struct deque** switch_points);
static int timeline_history_create(struct timeline_history** entry);
static int wal_range_create(uint32_t tli, char* start_lsn, char* stop_lsn, struct json** range);
static int add_pg_manifest_info(struct pgbackrest_manifest* manifest, struct json* pg_manifest);
static int get_and_set_file_manifest(struct art* manifests, struct pgbackrest_backup_info* backup, char* reference_backup_id, char* target_data_dir, char* relative_path, struct pgbackrest_manifest* manifest, struct json* pg_manifest, struct csv_writer* writer);
static int insert_manifest_files(struct art* manifests, char* backup_id, struct json** files);
static void manifest_files_destroy_cb(uintptr_t data);
static struct json* find_manifest_file(struct manifest_files* mf, char* relative_path);
static int link_backups(char* data_dir, struct pgbackrest_backup_info* from_bck, struct pgbackrest_backup_info* to_bck);

int
pgmoneta_migrate_pgbackrest(char* source_data_dir, char* source_wal_dir, char* target_base_dir, char* backup_id, char* server, char* workspace, bool dry_run)
{
   char* target_data_dir = NULL;
   char* target_wal_dir = NULL;
   char* staging_wal_dir = NULL;
   char* password = NULL;
   struct art* backups = NULL;
   struct art* manifests = NULL;
   struct art* created_backups = NULL;
   struct art* created_wal = NULL;
   struct art* markers = NULL;
   struct art_iterator* iter = NULL;
   struct pgbackrest_backup_info* bck = NULL;
   struct pgbackrest_backup_info* prev_backup = NULL;

   if (pgmoneta_art_create(&manifests) || pgmoneta_art_create(&created_backups) ||
       pgmoneta_art_create(&created_wal) || pgmoneta_art_create(&markers))
   {
      pgmoneta_log_error("Failed to allocate the migration state");
      goto error;
   }

   pgmoneta_log_info("Start migration from pgBackRest, workspace %s", workspace);
   build_target_dir(target_base_dir, server, &target_data_dir, &target_wal_dir);

   if (load_backup_info(source_data_dir, workspace, &password, &backups))
   {
      pgmoneta_log_error("Failed to load backup info from %s", source_data_dir);
      goto error;
   }

   bck = (struct pgbackrest_backup_info*)pgmoneta_art_search(backups, backup_id);
   if (bck == NULL)
   {
      pgmoneta_log_error("Unable to find backup info of %s", backup_id);
      goto error;
   }
   else
   {
      pgmoneta_log_info("Found backup info of %s, backup start time %ld", backup_id, bck->start_time);
   }

   if (check_target_labels(backups, bck, target_data_dir))
   {
      goto error;
   }

   if (dry_run)
   {
      pgmoneta_log_info("Dry run: %s and %d parent backup(s) can be migrated to %s", backup_id, bck->backup_chain_size, target_data_dir);
      goto done;
   }

   pgmoneta_log_info("Creating backup directory %s and %s", target_data_dir, target_wal_dir);
   if (pgmoneta_mkdir(target_data_dir))
   {
      pgmoneta_log_error("Failed to create target data directory at %s", target_data_dir);
      goto error;
   }

   if (pgmoneta_mkdir(target_wal_dir))
   {
      pgmoneta_log_error("Failed to create target wal directory at %s", target_wal_dir);
      goto error;
   }

   /* The backups take their WAL from here, and only what pgmoneta doesn't have yet goes to the archive */
   staging_wal_dir = pgmoneta_format_and_append(NULL, "%swal/", workspace);
   if (staging_wal_dir == NULL || pgmoneta_mkdir(staging_wal_dir))
   {
      pgmoneta_log_error("Failed to create the WAL staging directory in %s", workspace);
      goto error;
   }

   pgmoneta_log_info("Extracting WAL segments from %s to %s", source_wal_dir, staging_wal_dir);
   if (migrate_wal_segments(workspace, source_wal_dir, staging_wal_dir))
   {
      pgmoneta_log_error("Failed to extract WAL segments from %s to %s", source_wal_dir, staging_wal_dir);
      goto error;
   }

   for (int i = 0; i < bck->backup_chain_size; i++)
   {
      char* parent_backup_id = bck->backup_chain[i];
      pgmoneta_log_info("Start migrating parent backup %s", parent_backup_id);
      struct pgbackrest_backup_info* b = (struct pgbackrest_backup_info*)pgmoneta_art_search(backups, parent_backup_id);
      if (b == NULL)
      {
         pgmoneta_log_error("Failed to find parent backup %s", parent_backup_id);
         goto error;
      }
      if (migrate_pgbackrest_backup(manifests, prev_backup, b, password, workspace, source_data_dir, target_data_dir, staging_wal_dir, created_backups, markers))
      {
         pgmoneta_log_error("Failed to migrate backup %s", b->backup_id);
         goto error;
      }
      prev_backup = b;
      pgmoneta_log_info("Successfully migrated parent backup %s", parent_backup_id);
   }

   pgmoneta_log_info("Start migrating backup %s", bck->backup_id);
   if (migrate_pgbackrest_backup(manifests, prev_backup, bck, password, workspace, source_data_dir, target_data_dir, staging_wal_dir, created_backups, markers))
   {
      pgmoneta_log_error("Failed to migrate backup %s", bck->backup_id);
      goto error;
   }
   pgmoneta_log_info("Successfully migrated backup(s) from %s to %s", bck->backup_id, target_base_dir);

   pgmoneta_log_info("Migrating WAL segments to %s", target_wal_dir);
   if (publish_wal(staging_wal_dir, target_wal_dir, created_wal))
   {
      pgmoneta_log_error("Failed to migrate WAL segments to %s", target_wal_dir);
      goto error;
   }

   if (compress_encrypt_wal(&created_wal))
   {
      pgmoneta_log_error("Failed to compress or encrypt the WAL migrated to %s", target_wal_dir);
      goto error;
   }

   /* Only now is every migrated backup complete, with its WAL */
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

done:
   free(password);
   free(target_data_dir);
   free(target_wal_dir);
   free(staging_wal_dir);
   pgmoneta_art_destroy(backups);
   pgmoneta_art_destroy(manifests);
   pgmoneta_art_destroy(created_backups);
   pgmoneta_art_destroy(created_wal);
   pgmoneta_art_destroy(markers);
   return 0;

error:
   pgmoneta_art_iterator_destroy(iter);
   /* Only what this run wrote, the markers last so a backup is never left without one */
   delete_created(created_wal, false);
   delete_created(created_backups, true);
   delete_created(markers, false);
   free(target_data_dir);
   free(target_wal_dir);
   free(staging_wal_dir);
   free(password);
   pgmoneta_art_destroy(backups);
   pgmoneta_art_destroy(manifests);
   pgmoneta_art_destroy(created_backups);
   pgmoneta_art_destroy(created_wal);
   pgmoneta_art_destroy(markers);
   return 1;
}

static int
check_target_labels(struct art* backups, struct pgbackrest_backup_info* bck, char* target_data_dir)
{
   char* label = NULL;
   char* path = NULL;
   char* marker = NULL;
   struct pgbackrest_backup_info* b = NULL;

   for (int i = 0; i <= bck->backup_chain_size; i++)
   {
      b = i < bck->backup_chain_size ? (struct pgbackrest_backup_info*)pgmoneta_art_search(backups, bck->backup_chain[i]) : bck;
      if (b == NULL)
      {
         pgmoneta_log_error("Failed to find parent backup %s", bck->backup_chain[i]);
         goto error;
      }

      label = b->target_backup_id;
      path = pgmoneta_format_and_append(NULL, "%s%s", target_data_dir, label);
      marker = pgmoneta_format_and_append(NULL, "%s%s%s", target_data_dir, label, BACKUP_INCOMPLETE_SUFFIX);
      if (path == NULL || marker == NULL)
      {
         goto error;
      }

      if (pgmoneta_exists(path) || pgmoneta_exists(marker))
      {
         pgmoneta_log_error("Backup %s already exists in %s, so %s can't be migrated", label, target_data_dir, b->backup_id);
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

static int
get_existing_wal(char* target_wal_dir, struct art** existing)
{
   char* key = NULL;
   char* dot = NULL;
   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;
   struct art* names = NULL;

   *existing = NULL;

   if (pgmoneta_art_create(&names))
   {
      goto error;
   }

   if (pgmoneta_exists(target_wal_dir))
   {
      if (pgmoneta_get_files(PGMONETA_FILE_TYPE_ALL, target_wal_dir, false, &files) ||
          pgmoneta_deque_iterator_create(files, &iter))
      {
         goto error;
      }

      while (pgmoneta_deque_iterator_next(iter))
      {
         key = pgmoneta_append(NULL, (char*)pgmoneta_value_data(iter->value));
         if (key == NULL)
         {
            goto error;
         }

         /* A segment that is still being streamed, or a file a compression left behind,
          * doesn't have the whole segment, so the one from the source is still copied */
         if (pgmoneta_ends_with(key, ".partial") || pgmoneta_ends_with(key, ".tmp"))
         {
            free(key);
            key = NULL;
            continue;
         }

         /* A segment is there in any form, compressed or encrypted */
         if (!pgmoneta_ends_with(key, HISTORY_SUFFIX) && (dot = strchr(key, '.')) != NULL)
         {
            *dot = '\0';
         }

         if (pgmoneta_art_insert(names, key, (uintptr_t)true, ValueBool))
         {
            goto error;
         }

         free(key);
         key = NULL;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);

   *existing = names;

   return 0;

error:
   free(key);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);
   pgmoneta_art_destroy(names);
   return 1;
}

static int
publish_wal(char* staging_wal_dir, char* target_wal_dir, struct art* created_wal)
{
   char* key = NULL;
   char* dot = NULL;
   char* from = NULL;
   char* to = NULL;
   struct art* existing = NULL;
   struct deque* files = NULL;
   struct deque_iterator* iter = NULL;

   if (get_existing_wal(target_wal_dir, &existing) ||
       pgmoneta_get_files(PGMONETA_FILE_TYPE_ALL, staging_wal_dir, false, &files) ||
       pgmoneta_deque_iterator_create(files, &iter))
   {
      pgmoneta_log_error("Failed to list the WAL in %s and %s", staging_wal_dir, target_wal_dir);
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* name = (char*)pgmoneta_value_data(iter->value);

      key = pgmoneta_append(NULL, name);
      if (key == NULL)
      {
         goto error;
      }
      if (!pgmoneta_ends_with(key, HISTORY_SUFFIX) && (dot = strchr(key, '.')) != NULL)
      {
         *dot = '\0';
      }

      if (pgmoneta_art_contains_key(existing, key))
      {
         pgmoneta_log_debug("Keeping %s that is already in %s", name, target_wal_dir);
      }
      else
      {
         from = pgmoneta_format_and_append(NULL, "%s%s", staging_wal_dir, name);
         to = pgmoneta_format_and_append(NULL, "%s%s", target_wal_dir, name);
         if (from == NULL || to == NULL)
         {
            goto error;
         }

         /* Never replace a file pgmoneta has, like the .partial segment it is streaming into */
         if (pgmoneta_exists(to))
         {
            pgmoneta_log_debug("Keeping %s that is already in %s", name, target_wal_dir);
         }
         else if (pgmoneta_art_insert(created_wal, to, (uintptr_t)true, ValueBool) ||
                  pgmoneta_copy_file(from, to, NULL))
         {
            pgmoneta_log_error("Failed to copy %s to %s", name, target_wal_dir);
            goto error;
         }
         free(from);
         free(to);
         from = NULL;
         to = NULL;
      }

      free(key);
      key = NULL;
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);
   pgmoneta_art_destroy(existing);

   return 0;

error:
   free(key);
   free(from);
   free(to);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(files);
   pgmoneta_art_destroy(existing);
   return 1;
}

static int
compress_encrypt_wal(struct art** created_wal)
{
   const char* suffix = NULL;
   char* path = NULL;
   struct art* done = NULL;
   struct art_iterator* iter = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;

   if (conf->compression_type == COMPRESSION_NONE && conf->common.encryption == ENCRYPTION_NONE)
   {
      return 0;
   }

   if (pgmoneta_art_create(&done) || pgmoneta_art_iterator_create(*created_wal, &iter))
   {
      goto error;
   }

   while (pgmoneta_art_iterator_next(iter))
   {
      path = pgmoneta_append(NULL, iter->key);
      if (path == NULL)
      {
         goto error;
      }

      /* A .partial segment stays as it is, as pgmoneta_compress_directory() leaves it */
      if (pgmoneta_ends_with(path, ".partial"))
      {
         if (pgmoneta_art_insert(done, path, (uintptr_t)true, ValueBool))
         {
            goto error;
         }
         free(path);
         path = NULL;
         continue;
      }

      if (conf->compression_type != COMPRESSION_NONE)
      {
         char* to = NULL;

         if (pgmoneta_compression_get_suffix(conf->compression_type, &suffix) || suffix == NULL)
         {
            pgmoneta_log_error("No suffix for compression %d", conf->compression_type);
            goto error;
         }

         to = pgmoneta_format_and_append(NULL, "%s%s", path, suffix);
         if (to == NULL)
         {
            goto error;
         }

         /* Record the new name first, so a failure leaves nothing unrecorded */
         if (pgmoneta_art_insert(done, to, (uintptr_t)true, ValueBool))
         {
            free(to);
            goto error;
         }
         if (pgmoneta_compress_file(path, to, conf->compression_type, NULL))
         {
            pgmoneta_log_error("Failed to compress %s", path);
            free(to);
            goto error;
         }

         free(path);
         path = to;
      }

      if (conf->common.encryption != ENCRYPTION_NONE)
      {
         char* to = pgmoneta_format_and_append(NULL, "%s.aes", path);

         if (to == NULL)
         {
            goto error;
         }

         if (pgmoneta_art_insert(done, to, (uintptr_t)true, ValueBool))
         {
            free(to);
            goto error;
         }
         if (pgmoneta_encrypt_file(path, to, NULL))
         {
            pgmoneta_log_error("Failed to encrypt %s", path);
            free(to);
            goto error;
         }

         free(path);
         path = to;
      }

      if (pgmoneta_art_insert(done, path, (uintptr_t)true, ValueBool))
      {
         goto error;
      }
      free(path);
      path = NULL;
   }

   pgmoneta_art_iterator_destroy(iter);
   pgmoneta_art_destroy(*created_wal);
   *created_wal = done;

   return 0;

error:
   free(path);
   pgmoneta_art_iterator_destroy(iter);
   /* Both lists hold what may be on disk now, so the caller removes all of it */
   if (done != NULL)
   {
      struct art_iterator* d = NULL;

      if (!pgmoneta_art_iterator_create(done, &d))
      {
         while (pgmoneta_art_iterator_next(d))
         {
            if (pgmoneta_art_insert(*created_wal, d->key, (uintptr_t)true, ValueBool))
            {
               pgmoneta_log_warn("%s may be left behind by the failed migration", d->key);
            }
         }
         pgmoneta_art_iterator_destroy(d);
      }
      pgmoneta_art_destroy(done);
   }
   return 1;
}

static void
delete_created(struct art* created, bool directories)
{
   struct art_iterator* iter = NULL;

   if (created == NULL || pgmoneta_art_iterator_create(created, &iter))
   {
      return;
   }

   while (pgmoneta_art_iterator_next(iter))
   {
      if (!pgmoneta_exists(iter->key))
      {
         continue;
      }

      pgmoneta_log_warn("Removing %s, written by the failed migration", iter->key);
      if (directories)
      {
         pgmoneta_delete_directory(iter->key);
      }
      else
      {
         pgmoneta_delete_file(iter->key, NULL);
      }
   }

   pgmoneta_art_iterator_destroy(iter);
}

static int
load_backup_info(char* source_dir, char* workspace, char** password, struct art** backups)
{
   char* backup_info_path = NULL;
   char* dest = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;

   backup_info_path = pgmoneta_append(backup_info_path, source_dir);
   backup_info_path = pgmoneta_append(backup_info_path, PGBACKREST_BACKUP_INFO);
   dest = pgmoneta_append(dest, workspace);
   dest = pgmoneta_append(dest, PGBACKREST_BACKUP_INFO);

   pgmoneta_log_info("Extracting backup info from %s to %s", backup_info_path, dest);
   if (decrypt_or_copy(conf->muse.source_password, backup_info_path, dest))
   {
      pgmoneta_log_error("Failed to decrypt backup info at %s", backup_info_path);
      goto error;
   }

   if (parse_pgbackrest_backup_info(dest, password, backups))
   {
      pgmoneta_log_error("Failed to parse backup info at %s", dest);
      goto error;
   }

   free(dest);
   free(backup_info_path);
   return 0;
error:
   free(dest);
   free(backup_info_path);
   return 1;
}

static int
load_archive_password(char* source_wal_dir, char* workspace_dir, char** password)
{
   char* archive_info_path = NULL;
   char* workspace_path = NULL;
   char* pass = NULL;
   FILE* file = NULL;
   char buffer[INFO_BUFFER_SIZE];
   struct main_configuration* conf = NULL;

   *password = NULL;

   conf = (struct main_configuration*)shmem;
   // I'm too tired to add another configuration so I'm going to assume archive.info
   // exists one level above the actual archive based on pgbackrest directory structure
   archive_info_path = pgmoneta_format_and_append(archive_info_path, "%s../archive.info", source_wal_dir);
   workspace_path = pgmoneta_format_and_append(workspace_path, "%sarchive.info", workspace_dir);
   if (decrypt_or_copy(conf->muse.source_password, archive_info_path, workspace_path))
   {
      pgmoneta_log_error("Failed to decrypt archive info at %s", archive_info_path);
      goto error;
   }

   if (pgmoneta_fopen_secure(workspace_path, "r", &file))
   {
      pgmoneta_log_error("Failed to open decrypted archive info at %s", workspace_path);
      goto error;
   }

   while ((fgets(&buffer[0], sizeof(buffer), file)) != NULL)
   {
      char key[INFO_BUFFER_SIZE];
      char value[INFO_BUFFER_SIZE];
      char* ptr = NULL;

      if (buffer[0] == '\n' || buffer[0] == '[')
      {
         continue;
      }
      memset(&key[0], 0, sizeof(key));
      memset(&value[0], 0, sizeof(value));

      ptr = strtok(&buffer[0], "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&key[0], ptr, strlen(ptr));

      ptr = strtok(NULL, "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&value[0], ptr, strlen(ptr) - 1);

      if (pgmoneta_compare_string(PGBACKREST_PASSWORD_KEY, &key[0]))
      {
         // remove the double quotes
         value[strlen(value) - 1] = 0;
         pass = pgmoneta_append(pass, &value[1]);
      }
   }

   *password = pass;

   free(archive_info_path);
   free(workspace_path);
   fclose(file);
   return 0;
error:
   free(archive_info_path);
   free(workspace_path);
   free(pass);
   if (file != NULL)
   {
      fclose(file);
   }
   return 1;
}

static void
build_target_dir(char* source_dir, char* server, char** target_data_dir, char** target_wal_dir)
{
   char* ddir = NULL;
   char* wdir = NULL;
   *target_data_dir = NULL;
   *target_wal_dir = NULL;

   ddir = pgmoneta_append(ddir, source_dir);
   ddir = pgmoneta_append(ddir, server);
   ddir = pgmoneta_append(ddir, "/backup/");

   wdir = pgmoneta_append(wdir, source_dir);
   wdir = pgmoneta_append(wdir, server);
   wdir = pgmoneta_append(wdir, "/wal/");

   *target_data_dir = ddir;
   *target_wal_dir = wdir;
}

static int
parse_pgbackrest_backup_info(char* path, char** password, struct art** backups)
{
   struct art* dict = NULL;
   struct json* backup_data = NULL;
   struct pgbackrest_backup_info* bck = NULL;
   char* pass = NULL;
   char buffer[INFO_BUFFER_SIZE];
   char section[128];
   FILE* file = NULL;

   *password = NULL;
   *backups = NULL;

   pgmoneta_art_create(&dict);

   if (pgmoneta_fopen_secure(path, "r", &file))
   {
      pgmoneta_log_error("Could not open file %s: %s", path, strerror(errno));
      errno = 0;
      goto error;
   }

   while ((fgets(&buffer[0], sizeof(buffer), file)) != NULL)
   {
      char key[INFO_BUFFER_SIZE];
      char value[INFO_BUFFER_SIZE];
      char* ptr = NULL;

      if (buffer[0] == '\n')
      {
         continue;
      }

      if (buffer[0] == '[')
      {
         memset(section, 0, sizeof(section));
         memcpy(section, buffer, strlen(buffer) - 1);
         continue;
      }

      memset(&key[0], 0, sizeof(key));
      memset(&value[0], 0, sizeof(value));

      ptr = strtok(&buffer[0], "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&key[0], ptr, strlen(ptr));

      ptr = strtok(NULL, "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&value[0], ptr, strlen(ptr) - 1);

      if (pgmoneta_compare_string(section, "[backup:current]"))
      {
         if (pgmoneta_json_parse_string(value, &backup_data))
         {
            pgmoneta_log_error("unable to parse backup info %s", value);
            goto error;
         }
         if (pgbackrest_backup_info_create(key, backup_data, &bck))
         {
            pgmoneta_log_error("unable to create backup info %s", key);
            goto error;
         }
         if (insert_pgbackrest_backup_info(key, bck, dict))
         {
            pgmoneta_log_error("unable to insert backup info");
            goto error;
         }
         bck = NULL;
         pgmoneta_json_destroy(backup_data);
         backup_data = NULL;
      }
      else if (pgmoneta_compare_string(PGBACKREST_PASSWORD_KEY, &key[0]))
      {
         // remove the double quotes
         value[strlen(value) - 1] = 0;
         pass = pgmoneta_append(pass, &value[1]);
      }
   }

   if (file != NULL)
   {
      fclose(file);
   }

   *password = pass;
   *backups = dict;
   return 0;

error:

   if (file != NULL)
   {
      fclose(file);
   }

   free(pass);
   pgmoneta_art_destroy(dict);
   pgmoneta_json_destroy(backup_data);
   pgbackrest_backup_info_destroy(bck);
   return 1;
}

static int
insert_pgbackrest_backup_info(char* backup_id, struct pgbackrest_backup_info* backup, struct art* backups)
{
   struct value_config vc = {.destroy_data = &pgbackrest_backup_info_destroy_cb,
                             .to_string = NULL};
   return pgmoneta_art_insert_with_config(backups, backup_id, (uintptr_t)backup, &vc);
}

static int
pgbackrest_backup_info_create(char* backup_id, struct json* info, struct pgbackrest_backup_info** backup)
{
   struct pgbackrest_backup_info* b = NULL;
   struct json_iterator* iter = NULL;
   struct json* backup_chain = NULL;
   char* type = NULL;
   int idx = 0;

   *backup = NULL;
   if (info == NULL || info->type != JSONItem)
   {
      pgmoneta_log_error("Incorrect backup info type");
      goto error;
   }

   b = calloc(1, sizeof(*b));
   if (b == NULL)
   {
      goto error;
   }
   b->archive_start = pgmoneta_append(b->archive_start, (char*)pgmoneta_json_get(info, "backup-archive-start"));
   b->archive_stop = pgmoneta_append(b->archive_stop, (char*)pgmoneta_json_get(info, "backup-archive-stop"));
   b->lsn_start = pgmoneta_append(b->lsn_start, (char*)pgmoneta_json_get(info, "backup-lsn-start"));
   b->lsn_stop = pgmoneta_append(b->lsn_stop, (char*)pgmoneta_json_get(info, "backup-lsn-stop"));
   b->restore_size = (size_t)pgmoneta_json_get(info, "backup-info-size");
   b->start_time = (time_t)pgmoneta_json_get(info, "backup-timestamp-start");
   assert(b->restore_size != 0 && b->start_time != 0);

   type = (char*)pgmoneta_json_get(info, "backup-type");
   if (pgmoneta_compare_string(type, "full"))
   {
      b->type = TYPE_FULL;
   }
   else if (pgmoneta_compare_string(type, "incr"))
   {
      b->type = TYPE_INCREMENTAL;
   }
   else if (pgmoneta_compare_string(type, "diff"))
   {
      b->type = TYPE_DIFFERENTIAL;
   }
   else
   {
      pgmoneta_log_error("unrecognized backup type %s, backup id %s", type, backup_id);
      goto error;
   }

   b->backup_id = pgmoneta_append(b->backup_id, backup_id);
   b->target_backup_id = get_target_backup_id(b->start_time);
   if (b->target_backup_id == NULL)
   {
      goto error;
   }
   if (pgmoneta_json_contains_key(info, "backup-prior"))
   {
      b->backup_parent = pgmoneta_append(b->backup_parent, (char*)pgmoneta_json_get(info, "backup-prior"));

      backup_chain = (struct json*)pgmoneta_json_get(info, "backup-reference");

      if (backup_chain == NULL || backup_chain->type != JSONArray)
      {
         pgmoneta_log_error("Incorrect backup reference type");
         goto error;
      }

      int chain_size = pgmoneta_json_array_length(backup_chain);
      if (chain_size > 0)
      {
         b->backup_chain = calloc(chain_size, sizeof(*b->backup_chain));
         if (b->backup_chain == NULL)
         {
            goto error;
         }
      }
      b->backup_chain_size = chain_size;
      if (pgmoneta_json_iterator_create(backup_chain, &iter))
      {
         goto error;
      }
      while (pgmoneta_json_iterator_next(iter))
      {
         b->backup_chain[idx] = pgmoneta_append(b->backup_chain[idx], (char*)iter->value->data);
         idx++;
      }
      assert(idx == b->backup_chain_size);
   }
   pgmoneta_json_iterator_destroy(iter);
   *backup = b;

   return 0;

error:
   pgbackrest_backup_info_destroy(b);
   pgmoneta_json_iterator_destroy(iter);
   return 1;
}

static void
pgbackrest_backup_info_destroy(struct pgbackrest_backup_info* backup)
{
   if (backup == NULL)
   {
      return;
   }
   free(backup->lsn_start);
   free(backup->lsn_stop);
   free(backup->archive_start);
   free(backup->archive_stop);
   for (int i = 0; i < backup->backup_chain_size; i++)
   {
      free(backup->backup_chain[i]);
   }
   free(backup->backup_chain);
   free(backup->backup_parent);
   free(backup->backup_id);
   free(backup->target_backup_id);
   free(backup);
}

static int
pgbackrest_backup_info_validate(struct pgbackrest_backup_info* bck)
{
   if (bck == NULL)
   {
      pgmoneta_log_error("Expecting non NULL backup info");
      goto error;
   }
   if (bck->archive_start == NULL || strlen(bck->archive_start) == 0)
   {
      pgmoneta_log_error("Expecting non empty backup archive start");
      goto error;
   }
   else if (!pgmoneta_is_wal_file(bck->archive_start))
   {
      pgmoneta_log_error("Invalid backup archive start");
      goto error;
   }
   if (bck->archive_stop == NULL || strlen(bck->archive_stop) == 0)
   {
      pgmoneta_log_error("Expecting non empty backup archive stop");
      goto error;
   }
   else if (!pgmoneta_is_wal_file(bck->archive_stop))
   {
      pgmoneta_log_error("Invalid backup archive stop");
      goto error;
   }
   if (bck->lsn_start == NULL || strlen(bck->lsn_start) == 0)
   {
      pgmoneta_log_error("Expecting non empty backup lsn start");
      goto error;
   }
   if (bck->lsn_stop == NULL || strlen(bck->lsn_stop) == 0)
   {
      pgmoneta_log_error("Expecting non empty backup lsn stop");
      goto error;
   }
   if (bck->backup_id == NULL || strlen(bck->backup_id) == 0)
   {
      pgmoneta_log_error("Expecting non empty backup ID");
      goto error;
   }
   if (bck->backup_parent != NULL && bck->backup_chain_size == 0)
   {
      pgmoneta_log_error("Expecting non empty backup chain when the backup has parent");
      goto error;
   }
   return 0;
error:
   return 1;
}

static void
pgbackrest_backup_info_destroy_cb(uintptr_t data)
{
   pgbackrest_backup_info_destroy((struct pgbackrest_backup_info*)data);
}

static char*
get_target_backup_id(time_t start_time)
{
   char id[BACKUP_ID_SIZE];
   struct tm* time_info = localtime(&start_time);

   if (time_info == NULL || strftime(id, sizeof(id), "%Y%m%d%H%M%S", time_info) == 0)
   {
      return NULL;
   }
   return strdup(id);
}

static int
migrate_pgbackrest_backup(struct art* manifests, struct pgbackrest_backup_info* prev_backup_info, struct pgbackrest_backup_info* backup_info, char* password, char* root_workspace, char* source_dir, char* target_data_dir, char* target_wal_dir, struct art* created_backups, struct art* markers)
{
   char marker[MAX_PATH];
   FILE* marker_file = NULL;
   char source_backup_path[MAX_PATH];
   char source_backup_data_path[MAX_PATH];
   char target_backup_path[MAX_PATH];
   char target_backup_data_path[MAX_PATH];
   char workspace[MAX_PATH];
   char data_workspace[MAX_PATH];
   uint32_t start_tli = 0;
   uint32_t stop_tli = 0;
   struct backup* backup = NULL;
   struct pgbackrest_manifest* manifest = NULL;
   struct art_iterator* file_iter = NULL;
   struct art_iterator* dir_iter = NULL;
   struct json* pg_manifest = NULL;
   struct csv_writer* writer = NULL;
   char* manifest_path = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;

   if (pgbackrest_backup_info_validate(backup_info))
   {
      pgmoneta_log_error("Failed to validate backup info");
      goto error;
   }

   if (pgmoneta_json_create(&pg_manifest))
   {
      pgmoneta_log_error("Failed to created pg manifest json");
      goto error;
   }

   memset(target_backup_path, 0, sizeof(target_backup_path));
   memset(source_backup_path, 0, sizeof(source_backup_path));
   memset(target_backup_data_path, 0, sizeof(target_backup_data_path));
   memset(source_backup_data_path, 0, sizeof(source_backup_data_path));
   memset(workspace, 0, sizeof(workspace));
   memset(data_workspace, 0, sizeof(data_workspace));

   snprintf(source_backup_path, sizeof(source_backup_path), "%s%s/", source_dir, backup_info->backup_id);
   snprintf(target_backup_path, sizeof(target_backup_path), "%s%s/", target_data_dir, backup_info->target_backup_id);
   snprintf(workspace, sizeof(workspace), "%s%s/", root_workspace, backup_info->backup_id);
   snprintf(source_backup_data_path, sizeof(source_backup_data_path), "%s%s/pg_data/", source_dir, backup_info->backup_id);
   snprintf(target_backup_data_path, sizeof(target_backup_data_path), "%s%s/data/", target_data_dir, backup_info->target_backup_id);
   snprintf(data_workspace, sizeof(data_workspace), "%s%s/data/", root_workspace, backup_info->backup_id);
   manifest_path = pgmoneta_format_and_append(manifest_path, "%s%s/%s", target_data_dir, backup_info->target_backup_id, "backup.manifest");

   printf("Migrating backup %s from %s to %s\n", backup_info->backup_id, source_backup_path, target_backup_path);
   pgmoneta_log_info("Start to migrate backup %s from %s to %s", backup_info->backup_id, source_backup_path, target_backup_path);
   if (get_current_timeline(backup_info->archive_start, &start_tli))
   {
      pgmoneta_log_error("Failed to extract current timeline from %s", backup_info->archive_start);
      goto error;
   }

   pgmoneta_log_info("Current backup start timeline: %" PRIx32, start_tli);

   if (get_current_timeline(backup_info->archive_stop, &stop_tli))
   {
      pgmoneta_log_error("Failed to extract current timeline from %s", backup_info->archive_stop);
      goto error;
   }

   pgmoneta_log_info("Current backup stop timeline: %" PRIx32, stop_tli);

   if (pgmoneta_mkdir(workspace))
   {
      pgmoneta_log_error("Failed to create workspace directory %s", workspace);
      goto error;
   }

   /* Like a backup taken by pgmoneta, it stays marked as incomplete until the
    * whole migration succeeds, so pgmoneta removes it if muse is killed */
   pgmoneta_snprintf(marker, sizeof(marker), "%s%s%s", target_data_dir, backup_info->target_backup_id, BACKUP_INCOMPLETE_SUFFIX);
   if (pgmoneta_art_insert(markers, marker, (uintptr_t)true, ValueBool) ||
       pgmoneta_fopen_secure(marker, "w", &marker_file))
   {
      pgmoneta_log_error("Failed to mark %s as incomplete", target_backup_path);
      goto error;
   }
   fclose(marker_file);
   marker_file = NULL;

   if (pgmoneta_art_insert(created_backups, target_backup_path, (uintptr_t)true, ValueBool) ||
       pgmoneta_mkdir(target_backup_path))
   {
      pgmoneta_log_error("Failed to create backup directory %s", target_backup_path);
      goto error;
   }

   if (load_pgbackrest_manifest(password, source_backup_path, workspace, &manifest))
   {
      pgmoneta_log_error("Failed to load backup manifest %s%s", source_backup_path, PGBACKREST_BACKUP_MANIFEST);
      goto error;
   }

   if (pgmoneta_csv_writer_init(manifest_path, &writer))
   {
      pgmoneta_log_error("Could not create csv writer for %s", manifest_path);
      goto error;
   }

   pgmoneta_art_iterator_create(manifest->directories, &dir_iter);
   while (pgmoneta_art_iterator_next(dir_iter))
   {
      if (create_target_directory(target_backup_data_path, dir_iter->key))
      {
         goto error;
      }
   }

   pgmoneta_art_iterator_create(manifest->files, &file_iter);
   while (pgmoneta_art_iterator_next(file_iter))
   {
      if (pgmoneta_starts_with(file_iter->key, "pg_wal/summaries/"))
      {
         continue;
      }
      if (migrate_pgbackrest_file(manifests, backup_info, manifest,
                                  pg_manifest, target_data_dir, file_iter->key,
                                  source_dir, source_backup_data_path, target_backup_data_path,
                                  data_workspace, writer))
      {
         pgmoneta_log_error("Failed to migrate pgbackrest file: %s from %s to %s", file_iter->key, source_backup_data_path, target_backup_data_path);
         goto error;
      }
   }

   if (pgmoneta_manifest_write_directory_entries(writer, target_backup_data_path, ""))
   {
      pgmoneta_log_error("Could not record directory layout in %s", target_backup_data_path);
      goto error;
   }

   if (add_pg_manifest_info(manifest, pg_manifest))
   {
      pgmoneta_log_error("Failed to add manifest info to pg manifest");
      goto error;
   }

   //copy WAL segments
   pgmoneta_log_info("Start copying WAL segments to pg_wal");

   if (pgbackrest_handle_pg_wal(start_tli, stop_tli, target_wal_dir,
                                target_backup_data_path, backup_info->archive_start,
                                backup_info->archive_stop, backup_info->lsn_start,
                                backup_info->lsn_stop, pg_manifest))
   {
      pgmoneta_log_error("Failed to copy WAL segments from %s", target_wal_dir);
      goto error;
   }

   if (write_backup_manifest(target_backup_data_path, pg_manifest))
   {
      pgmoneta_log_error("Failed to write manifest to %s", target_backup_data_path);
      goto error;
   }

   if (set_backup_info(target_backup_data_path, backup_info, manifest, &backup))
   {
      pgmoneta_log_error("Failed to set backup info %s", target_backup_path);
      goto error;
   }

   //compress, encrypt, link
   if (conf->compression_type != COMPRESSION_NONE)
   {
      if (pgmoneta_compress_directory(-1, target_backup_data_path, conf->compression_type, NULL, NULL))
      {
         pgmoneta_log_error("Failed to compress data directory %s", target_backup_data_path);
         goto error;
      }
   }
   if (conf->common.encryption != ENCRYPTION_NONE)
   {
      if (pgmoneta_encrypt_directory(-1, target_backup_data_path, NULL, NULL))
      {
         pgmoneta_log_error("Failed to encrypt data directory %s", target_backup_data_path);
         goto error;
      }
   }
   if (prev_backup_info != NULL)
   {
      if (link_backups(target_data_dir, backup_info, prev_backup_info))
      {
         pgmoneta_log_error("Failed to link backup %s to %s", backup_info->target_backup_id, prev_backup_info->target_backup_id);
         goto error;
      }
   }

   backup->backup_size = pgmoneta_directory_size(target_backup_path);
   pgmoneta_log_info("Writing backup info to %s%s/backup.info", target_data_dir, backup->label);
   if (pgmoneta_save_info(target_data_dir, backup))
   {
      pgmoneta_log_error("Failed to write backup info to %s%s/backup.info", target_data_dir, backup->label);
      goto error;
   }
   pgmoneta_art_iterator_destroy(file_iter);
   pgmoneta_art_iterator_destroy(dir_iter);
   pgbackrest_manifest_destroy(manifest);
   pgmoneta_json_destroy(pg_manifest);
   pgmoneta_csv_writer_destroy(writer);
   free(manifest_path);
   free(backup);
   return 0;
error:
   pgmoneta_art_iterator_destroy(file_iter);
   pgmoneta_art_iterator_destroy(dir_iter);
   pgbackrest_manifest_destroy(manifest);
   pgmoneta_json_destroy(pg_manifest);
   pgmoneta_csv_writer_destroy(writer);
   free(manifest_path);
   free(backup);
   return 1;
}

static int
pgbackrest_manifest_create(struct pgbackrest_manifest** manifest)
{
   struct pgbackrest_manifest* m = NULL;
   *manifest = NULL;
   m = calloc(1, sizeof(*m));
   if (m == NULL)
   {
      return 1;
   }
   if (pgmoneta_art_create(&m->files) || pgmoneta_art_create(&m->directories))
   {
      pgbackrest_manifest_destroy(m);
      return 1;
   }
   *manifest = m;
   return 0;
}

static void
pgbackrest_manifest_destroy(struct pgbackrest_manifest* manifest)
{
   if (manifest == NULL)
   {
      return;
   }
   free(manifest->backup_password);
   for (int i = 0; i < manifest->number_of_references; i++)
   {
      free(manifest->references[i]);
   }
   free(manifest->references);
   pgmoneta_art_destroy(manifest->files);
   pgmoneta_art_destroy(manifest->directories);
   free(manifest);
}

static int
pgbackrest_manifest_validate(struct pgbackrest_manifest* manifest)
{
   if (manifest == NULL)
   {
      pgmoneta_log_error("Expecting non-NULL manifest");
      goto error;
   }
   if (manifest->files == NULL || manifest->files->size == 0)
   {
      pgmoneta_log_error("Expecting manifest files");
      goto error;
   }
   if (manifest->db_system_id == 0)
   {
      pgmoneta_log_error("Expecting database system ID in the manifest");
      goto error;
   }
   if (manifest->db_version <= 14)
   {
      pgmoneta_log_error("Backup db version is below 15: %" PRIu64, manifest->db_version);
      goto error;
   }
   return 0;
error:
   return 1;
}

static int
load_pgbackrest_manifest(char* password, char* source_backup_path, char* workspace, struct pgbackrest_manifest** manifest)
{
   char manifest_path[MAX_PATH];
   char dest[MAX_PATH];
   struct pgbackrest_manifest* m = NULL;

   *manifest = NULL;

   memset(manifest_path, 0, sizeof(manifest_path));
   memset(dest, 0, sizeof(dest));
   snprintf(manifest_path, sizeof(manifest_path), "%s%s", source_backup_path, PGBACKREST_BACKUP_MANIFEST);
   snprintf(dest, sizeof(dest), "%s%s", workspace, PGBACKREST_BACKUP_MANIFEST);

   pgmoneta_log_info("Extracting %s to %s", manifest_path, dest);
   if (decrypt_or_copy(password, manifest_path, dest))
   {
      pgmoneta_log_error("Failed to decrypt manifest %s to %s", manifest_path, dest);
      goto error;
   }
   pgmoneta_log_info("parsing manifest %s", dest);
   if (parse_pgbackrest_manifest(dest, &m))
   {
      pgmoneta_log_error("Failed to parse manifest at %s", dest);
      goto error;
   }
   if (pgbackrest_manifest_validate(m))
   {
      pgmoneta_log_error("Failed to validate manifest at %s", dest);
      goto error;
   }
   *manifest = m;

   return 0;
error:
   return 1;
}

static int
parse_pgbackrest_manifest(char* path, struct pgbackrest_manifest** manifest)
{
   struct pgbackrest_manifest* m = NULL;
   FILE* file = NULL;
   char buffer[INFO_BUFFER_SIZE];
   char section[128];
   struct json* file_info = NULL;
   struct json* group_info = NULL;

   *manifest = NULL;
   if (pgbackrest_manifest_create(&m))
   {
      goto error;
   }
   if (pgmoneta_fopen_secure(path, "r", &file))
   {
      pgmoneta_log_error("Could not open file %s: %s", path, strerror(errno));
      errno = 0;
      goto error;
   }

   while ((fgets(&buffer[0], sizeof(buffer), file)) != NULL)
   {
      char key[INFO_BUFFER_SIZE];
      char value[INFO_BUFFER_SIZE];
      char* ptr = NULL;

      if (buffer[0] == '\n')
      {
         continue;
      }

      if (buffer[0] == '[')
      {
         memset(section, 0, sizeof(section));
         memcpy(section, buffer, strlen(buffer) - 1);
         continue;
      }

      memset(&key[0], 0, sizeof(key));
      memset(&value[0], 0, sizeof(value));

      ptr = strtok(&buffer[0], "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&key[0], ptr, strlen(ptr));

      ptr = strtok(NULL, "=");

      if (ptr == NULL)
      {
         goto error;
      }

      memcpy(&value[0], ptr, strlen(ptr) - 1);

      if (pgmoneta_compare_string(section, "[target:file]"))
      {
         if (pgmoneta_json_parse_string(value, &file_info))
         {
            pgmoneta_log_error("unable to parse backup info %s", value);
            goto error;
         }
         // strip the pg_data/ entry
         pgmoneta_art_insert(m->files, &key[PG_DATA_PREFIX_LEN], (uintptr_t)file_info, ValueJSON);
         file_info = NULL;
      }
      else if (pgmoneta_compare_string(section, "[target:path]"))
      {
         if (!pgmoneta_compare_string(key, "pg_data"))
         {
            // group info for now is not used because pgmoneta currently doesn't change directory owner during restore
            if (pgmoneta_json_parse_string(value, &group_info))
            {
               pgmoneta_log_error("unable to parse backup info %s", value);
               goto error;
            }
            pgmoneta_art_insert(m->directories, &key[PG_DATA_PREFIX_LEN], (uintptr_t)group_info, ValueJSON);
            group_info = NULL;
         }
      }
      else if (pgmoneta_compare_string(PGBACKREST_PASSWORD_KEY, &key[0]))
      {
         // remove the double quotes
         value[strlen(value) - 1] = 0;
         m->backup_password = pgmoneta_append(m->backup_password, &value[1]);
      }
      else if (pgmoneta_compare_string("backup-bundle-raw", &key[0]))
      {
         m->bundle_raw = pgmoneta_compare_string(value, "true");
      }
      else if (pgmoneta_compare_string("backup-reference", &key[0]))
      {
         if (parse_references(value, m))
         {
            pgmoneta_log_error("Failed to parse backup references %s", value);
            goto error;
         }
      }
      else if (pgmoneta_compare_string("option-compress-type", &key[0]))
      {
         if (pgmoneta_compare_string(value, "\"none\""))
         {
            m->compression = COMPRESSION_NONE;
         }
         else if (pgmoneta_compare_string(value, "\"gz\""))
         {
            m->compression = COMPRESSION_CLIENT_GZIP;
         }
         else if (pgmoneta_compare_string(value, "\"bz2\""))
         {
            m->compression = COMPRESSION_CLIENT_BZIP2;
         }
         else if (pgmoneta_compare_string(value, "\"lz4\""))
         {
            m->compression = COMPRESSION_CLIENT_LZ4;
         }
         else if (pgmoneta_compare_string(value, "\"zst\""))
         {
            m->compression = COMPRESSION_CLIENT_ZSTD;
         }
         else
         {
            pgmoneta_log_error("Unrecognized compression method %s", value);
            goto error;
         }
      }
      else if (pgmoneta_compare_string("db-system-id", &key[0]))
      {
         if (pgmoneta_string_to_uint64(value, true, &m->db_system_id))
         {
            pgmoneta_log_error("Failed to get system ID from %s", value);
            goto error;
         }
      }
      else if (pgmoneta_compare_string("db-version", &key[0]))
      {
         // remove the double quotes
         value[strlen(value) - 1] = 0;
         if (pgmoneta_string_to_uint64(&value[1], false, &m->db_version))
         {
            pgmoneta_log_error("Failed to get db version from %s", value);
            goto error;
         }
      }
   }

   if (file != NULL)
   {
      fclose(file);
   }

   *manifest = m;
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }

   pgbackrest_manifest_destroy(m);
   return 1;
}

static int
migrate_pgbackrest_file(struct art* manifests, struct pgbackrest_backup_info* backup_info, struct pgbackrest_manifest* manifest, struct json* pg_manifest, char* target_data_dir, char* relative_path, char* source_dir, char* source_root_dir, char* target_root_dir, char* workspace_root_dir, struct csv_writer* writer)
{
   char* source_file_path = NULL;
   char* target_file_path = NULL;
   char* workspace_file_path = NULL;
   struct json* file_info = NULL;
   char* reference_backup_id = NULL;

   source_file_path = pgmoneta_format_and_append(source_file_path, "%s%s", source_root_dir, relative_path);
   target_file_path = pgmoneta_format_and_append(target_file_path, "%s%s", target_root_dir, relative_path);
   workspace_file_path = pgmoneta_format_and_append(workspace_file_path, "%s%s", workspace_root_dir, relative_path);

   switch (manifest->compression)
   {
      case COMPRESSION_CLIENT_GZIP:
         source_file_path = pgmoneta_append(source_file_path, ".gz");
         workspace_file_path = pgmoneta_append(workspace_file_path, ".gz");
         break;
      case COMPRESSION_CLIENT_LZ4:
         source_file_path = pgmoneta_append(source_file_path, ".lz4");
         workspace_file_path = pgmoneta_append(workspace_file_path, ".lz4");
         break;
      case COMPRESSION_CLIENT_ZSTD:
         source_file_path = pgmoneta_append(source_file_path, ".zst");
         workspace_file_path = pgmoneta_append(workspace_file_path, ".zst");
         break;
      case COMPRESSION_CLIENT_BZIP2:
         source_file_path = pgmoneta_append(source_file_path, ".bz2");
         workspace_file_path = pgmoneta_append(workspace_file_path, ".bz2");
         break;
      default:
         break;
   }

   file_info = (struct json*)pgmoneta_art_search(manifest->files, relative_path);
   if (file_info == NULL)
   {
      pgmoneta_log_error("Unable to find %s in the manifest", relative_path);
      goto error;
   }

   if (create_file_directory(target_root_dir, workspace_root_dir, relative_path))
   {
      pgmoneta_log_error("Failed to create directory for file %s: %s", target_file_path, strerror(errno));
      errno = 0;
      goto error;
   }

   if (pgmoneta_json_contains_key(file_info, PGBACKREST_FILE_REFERENCE))
   {
      reference_backup_id = (char*)pgmoneta_json_get(file_info, PGBACKREST_FILE_REFERENCE);
      if (reference_backup_id == NULL)
      {
         pgmoneta_log_error("Failed to get reference backup ID");
         goto error;
      }
      if (create_file_placeholder(target_file_path))
      {
         pgmoneta_log_error("Failed to create placeholder for file %s ", target_file_path);
         goto error;
      }
   }
   else if ((size_t)pgmoneta_json_get(file_info, "size") == 0)
   {
      if (create_file_placeholder(target_file_path))
      {
         pgmoneta_log_error("Failed to create empty file %s", target_file_path);
         goto error;
      }
   }
   else if (pgmoneta_json_contains_key(file_info, "bim"))
   {
      if (restore_block_incremental_file(manifest, source_dir, backup_info->backup_id, relative_path, file_info, target_file_path))
      {
         pgmoneta_log_error("Failed to restore block incremental file %s", relative_path);
         goto error;
      }
   }
   else if (pgmoneta_json_contains_key(file_info, "bni"))
   {
      if (extract_bundled_file(manifest, source_dir, backup_info->backup_id, file_info, target_file_path))
      {
         pgmoneta_log_error("Failed to extract bundled file %s", relative_path);
         goto error;
      }
   }
   else
   {
      if (decrypt_or_copy(manifest->backup_password, source_file_path, workspace_file_path))
      {
         pgmoneta_log_error("Failed to decrypt %s to %s", source_file_path, target_file_path);
         goto error;
      }
      if (manifest->compression == COMPRESSION_NONE)
      {
         if (pgmoneta_copy_file(workspace_file_path, target_file_path, NULL))
         {
            pgmoneta_log_error("Failed to copy %s -> %s", workspace_file_path, target_file_path);
            goto error;
         }
         pgmoneta_delete_file(workspace_file_path, NULL);
      }
      else if (pgmoneta_decompress_file(workspace_file_path, target_file_path, manifest->compression, NULL))
      {
         pgmoneta_log_error("Failed to decompress %s -> %s", workspace_file_path, target_file_path);
         goto error;
      }
   }

   if (get_and_set_file_manifest(manifests, backup_info, reference_backup_id, target_data_dir, relative_path, manifest, pg_manifest, writer))
   {
      pgmoneta_log_error("Failed to get or set manifest of file %s, backup ID %s", relative_path, backup_info->backup_id);
      goto error;
   }

   free(source_file_path);
   free(target_file_path);
   free(workspace_file_path);
   return 0;
error:
   free(source_file_path);
   free(target_file_path);
   free(workspace_file_path);
   return 1;
}

static int
create_target_directory(char* target_backup_data_path, char* relative_dir)
{
   char* path = NULL;

   path = pgmoneta_format_and_append(path, "%s%s/", target_backup_data_path, relative_dir);
   pgmoneta_log_info("Creating target directory %s", path);
   if (pgmoneta_mkdir(path))
   {
      pgmoneta_log_error("Failed to create target directory %s", path);
      goto error;
   }

   free(path);
   return 0;
error:
   free(path);
   return 1;
}

static int
create_file_directory(char* target_root_dir, char* workspace_root_dir, char* relative_path)
{
   char* path = NULL;
   char* workspace_path = NULL;
   path = pgmoneta_format_and_append(path, "%s%s", target_root_dir, relative_path);
   workspace_path = pgmoneta_format_and_append(workspace_path, "%s%s", workspace_root_dir, relative_path);

   char* dir = dirname(path);
   char* wspc_dir = dirname(workspace_path);

   if (!pgmoneta_exists(dir))
   {
      pgmoneta_log_debug("Creating directory for %s", dir);
      if (pgmoneta_mkdir(dir))
      {
         pgmoneta_log_error("Failed to create dir %s", dir);
         goto error;
      }
   }

   if (!pgmoneta_exists(wspc_dir))
   {
      pgmoneta_log_debug("Creating workspace directory for %s", wspc_dir);
      if (pgmoneta_mkdir(wspc_dir))
      {
         pgmoneta_log_error("Failed to create dir %s", wspc_dir);
         goto error;
      }
   }

   free(path);
   free(workspace_path);
   return 0;
error:
   free(path);
   free(workspace_path);
   return 1;
}

static int
create_file_placeholder(char* target_path)
{
   FILE* file = NULL;
   if (pgmoneta_fopen_secure(target_path, "w", &file))
   {
      pgmoneta_log_error("Unable to create placeholder file %s: %s", target_path, strerror(errno));
      errno = 0;
      goto error;
   }
   fclose(file);
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }
   return 1;
}

static int
migrate_wal_segments(char* workspace, char* source_dir, char* target_dir)
{
   struct dirent* entry;
   struct stat statbuf;
   DIR* d = opendir(source_dir);
   char* from = NULL;
   char* password = NULL;

   printf("Migrating WAL segments from %s to %s\n", source_dir, target_dir);
   pgmoneta_log_info("Migrating WAL segments from %s to %s\n", source_dir, target_dir);

   if (load_archive_password(source_dir, workspace, &password))
   {
      pgmoneta_log_error("Failed to load archive password");
      goto error;
   }

   if (d == NULL)
   {
      pgmoneta_log_error("Failed to open directory %s", source_dir);
      goto error;
   }

   while ((entry = readdir(d)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }
      from = pgmoneta_format_and_append(from, "%s%s", source_dir, entry->d_name);

      if (!stat(from, &statbuf))
      {
         if (S_ISDIR(statbuf.st_mode) && is_wal_dir(entry->d_name))
         {
            from = pgmoneta_append(from, "/");
            pgmoneta_log_info("Extracting WAL directory %s", from);
            if (extract_wal_segments(password, from, target_dir, workspace))
            {
               pgmoneta_log_error("Failed to extract WAL segments from %s", from);
               goto error;
            }
         }
         // handle history file, in pgbackrest archive only segments are compressed
         else if (S_ISREG(statbuf.st_mode) && pgmoneta_ends_with(entry->d_name, HISTORY_SUFFIX))
         {
            if (extract_wal_history(password, from, entry->d_name, target_dir))
            {
               pgmoneta_log_error("Failed to extract wal history from %s to %s", from, target_dir);
               goto error;
            }
         }
         else
         {
            pgmoneta_log_debug("Skipping directory/path %s", from);
         }
      }

      free(from);
      from = NULL;
   }

   if (d != NULL)
   {
      closedir(d);
   }
   free(from);
   free(password);
   return 0;
error:
   if (d != NULL)
   {
      closedir(d);
   }
   free(from);
   free(password);
   return 1;
}

static int
extract_wal_segments(char* password, char* source_dir, char* target_dir, char* workspace)
{
   struct dirent* entry;
   struct stat statbuf;
   DIR* d = NULL;
   char* path = NULL;
   char* decrypted_path = NULL;
   char* final_path = NULL;
   char* seg_name = NULL;
   int compression = COMPRESSION_NONE;

   d = opendir(source_dir);
   if (d == NULL)
   {
      pgmoneta_log_error("Failed to open directory %s", source_dir);
      goto error;
   }

   while ((entry = readdir(d)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") ||
          pgmoneta_compare_string(entry->d_name, "..") ||
          pgmoneta_contains(entry->d_name, ".backup"))
      {
         continue;
      }

      path = pgmoneta_format_and_append(path, "%s%s", source_dir, entry->d_name);

      if (stat(path, &statbuf) || !S_ISREG(statbuf.st_mode))
      {
         pgmoneta_log_debug("Skipping %s", path);
         free(path);
         path = NULL;
         continue;
      }

      if (extract_wal_file_info(entry->d_name, &seg_name, &compression))
      {
         pgmoneta_log_error("Failed to extract WAL file info from %s", entry->d_name);
         goto error;
      }

      decrypted_path = pgmoneta_format_and_append(decrypted_path, "%s%s", workspace, entry->d_name);
      final_path = pgmoneta_format_and_append(final_path, "%s%s", target_dir, seg_name);

      if (decrypt_or_copy(password, path, decrypted_path))
      {
         pgmoneta_log_error("Failed to decrypt WAL segments");
         goto error;
      }

      if (compression == COMPRESSION_NONE)
      {
         if (pgmoneta_move_file(decrypted_path, final_path))
         {
            pgmoneta_log_error("Failed to move %s to %s", decrypted_path, final_path);
            goto error;
         }
      }
      else if (pgmoneta_decompress_file(decrypted_path, final_path, compression, NULL))
      {
         pgmoneta_log_error("Failed to decompress %s to %s, compression mode %d", decrypted_path, final_path, compression);
         goto error;
      }

      if (pgmoneta_exists(decrypted_path))
      {
         pgmoneta_delete_file(decrypted_path, NULL);
      }

      free(path);
      free(decrypted_path);
      free(final_path);
      free(seg_name);
      decrypted_path = NULL;
      final_path = NULL;
      path = NULL;
      seg_name = NULL;
   }

   closedir(d);
   free(path);
   free(decrypted_path);
   free(final_path);
   free(seg_name);
   return 0;
error:

   if (d != NULL)
   {
      closedir(d);
   }
   if (decrypted_path != NULL && pgmoneta_exists(decrypted_path))
   {
      pgmoneta_delete_file(decrypted_path, NULL);
   }
   free(path);
   free(seg_name);
   free(decrypted_path);
   free(final_path);
   return 1;
}

static int
extract_wal_history(char* password, char* source_history, char* history_name, char* target_dir)
{
   char* target_history = NULL;

   target_history = pgmoneta_format_and_append(target_history, "%s%s", target_dir, history_name);
   pgmoneta_log_info("Extracting archive history from %s to %s", source_history, target_history);
   if (decrypt_or_copy(password, source_history, target_history))
   {
      pgmoneta_log_error("Failed to decrypt archive history at %s", source_history);
      goto error;
   }

   free(target_history);
   return 0;
error:
   free(target_history);
   return 1;
}

static int
decrypt_or_copy(char* password, char* from, char* to)
{
   if (password == NULL || strlen(password) == 0)
   {
      return pgmoneta_copy_file(from, to, NULL);
   }

   return pgmoneta_cbc_decrypt_salted_file(CBC_DIGEST_DEFAULT,
                                           false,
                                           (unsigned char*)password,
                                           strlen(password),
                                           from,
                                           to);
}

static bool
is_wal_dir(char* dir)
{
   if (strlen(dir) != 16)
      return false;

   for (int i = 0; i < 16; i++)
   {
      if (!isxdigit((unsigned char)dir[i]))
      {
         return false;
      }
   }
   return true;
}

static int
extract_wal_file_info(char* file_name, char** seg_name, int* compression)
{
   // example wal file name: 00000001000000000000006A-6df4da8ba173143537d03dcc41e3e8bf72360cc9.gz
   char buffer[MAX_PATH];
   char* token = NULL;
   char* subtoken = NULL;
   char* seg = NULL;
   char* saveptr1 = NULL;
   char* saveptr2 = NULL;
   int c = COMPRESSION_NONE;
   memset(buffer, 0, sizeof(buffer));
   memcpy(buffer, file_name, strlen(file_name));

   // 00000001000000000000006A-6df4da8ba173143537d03dcc41e3e8bf72360cc9
   token = strtok_r(buffer, ".", &saveptr1);
   if (token == NULL)
   {
      pgmoneta_log_error("Failed to tokenize file name %s", file_name);
      goto error;
   }

   // 00000001000000000000006A
   subtoken = strtok_r(token, "-", &saveptr2);
   if (subtoken == NULL)
   {
      pgmoneta_log_error("Failed to tokenize file name token %s", token);
      goto error;
   }

   seg = pgmoneta_append(seg, subtoken);

   if (!strncmp(file_name + strlen(subtoken), ".partial", strlen(".partial")))
   {
      seg = pgmoneta_append(seg, ".partial");
   }

   // gz
   token = strrchr(file_name, '.');
   if (token != NULL)
   {
      token++;
      if (pgmoneta_compare_string(token, "gz"))
      {
         c = COMPRESSION_CLIENT_GZIP;
      }
      else if (pgmoneta_compare_string(token, "bz2"))
      {
         c = COMPRESSION_CLIENT_BZIP2;
      }
      else if (pgmoneta_compare_string(token, "lz4"))
      {
         c = COMPRESSION_CLIENT_LZ4;
      }
      else if (pgmoneta_compare_string(token, "zst"))
      {
         c = COMPRESSION_CLIENT_ZSTD;
      }
   }

   *seg_name = seg;
   *compression = c;
   return 0;
error:
   free(seg);
   return 1;
}

static int
pgbackrest_handle_pg_wal(uint32_t start_tli, uint32_t stop_tli, char* wal_dir, char* target_backup_data_path, char* wal_start, char* wal_stop, char* lsn_start, char* lsn_stop, struct json* pg_manifest)
{
   char achv_stat_path[MAX_PATH];
   char summaries_path[MAX_PATH];
   char wal_file_from[MAX_PATH];
   char wal_stat_file_to[MAX_PATH];
   char wal_file_to[MAX_PATH];
   char wal_history_from[MAX_PATH];
   char wal_history_to[MAX_PATH];
   DIR* dir = NULL;
   char* history_path = NULL;
   struct json* wal_ranges = NULL;
   struct dirent* entry;
   bool ranges_added = false;

   pgmoneta_log_info("Copying WAL segments ranging from %s to %s", wal_start, wal_stop);

   memset(achv_stat_path, 0, sizeof(achv_stat_path));
   memset(summaries_path, 0, sizeof(summaries_path));

   if (wal_dir == NULL || target_backup_data_path == NULL ||
       wal_start == NULL || wal_stop == NULL ||
       lsn_start == NULL || lsn_stop == NULL ||
       pg_manifest == NULL)
   {
      pgmoneta_log_error("Invalid input for pgbackrest_handle_pg_wal");
      goto error;
   }

   snprintf(achv_stat_path, sizeof(achv_stat_path), "%s" PG_WAL_DIR "archive_status/", target_backup_data_path);
   snprintf(summaries_path, sizeof(summaries_path), "%s" PG_WAL_DIR "summaries/", target_backup_data_path);

   // postgres doesn't actually backup summaries file, so an empty folder is enough
   if (pgmoneta_mkdir(summaries_path))
   {
      pgmoneta_log_error("Failed to create the pg_wal/summaries/ directory");
      goto error;
   }

   if (pgmoneta_mkdir(achv_stat_path))
   {
      pgmoneta_log_error("Failed to create the pg_wal/archive_status/ directory");
      goto error;
   }

   dir = opendir(wal_dir);
   if (dir == NULL)
   {
      pgmoneta_log_error("Failed to open the WAL directory at %s", wal_dir);
      goto error;
   }
   while ((entry = readdir(dir)) != NULL)
   {
      if (entry->d_type != DT_REG)
      {
         continue;
      }
      if (!pgmoneta_is_wal_file(entry->d_name) ||
          strcmp(entry->d_name, wal_start) < 0 ||
          strcmp(entry->d_name, wal_stop) > 0)
      {
         continue;
      }
      memset(wal_file_from, 0, sizeof(wal_file_from));
      memset(wal_file_to, 0, sizeof(wal_file_to));
      memset(wal_stat_file_to, 0, sizeof(wal_stat_file_to));
      snprintf(wal_file_from, sizeof(wal_file_from), "%s%s", wal_dir, entry->d_name);
      snprintf(wal_file_to, sizeof(wal_file_to), "%s" PG_WAL_DIR "%s", target_backup_data_path, entry->d_name);
      // since we are copying the segment, we can safely assume the segnment archive is done
      // if not, the stat file won't be used anyway because pgmoneta relies on streaming replication instead of archive command :)
      snprintf(wal_stat_file_to, sizeof(wal_stat_file_to), "%s" PG_WAL_DIR "%s.done", target_backup_data_path, entry->d_name);
      if (create_file_placeholder(wal_stat_file_to))
      {
         pgmoneta_log_error("Failed to create WAL archive status file %s", wal_stat_file_to);
         goto error;
      }
      if (pgmoneta_copy_file(wal_file_from, wal_file_to, NULL))
      {
         pgmoneta_log_error("Failed to copy WAL segment from %s to %s", wal_file_from, wal_file_to);
         goto error;
      }
      pgmoneta_log_info("Copied wal segment %s to %s" PG_WAL_DIR, entry->d_name, target_backup_data_path);
   }
   closedir(dir);
   dir = NULL;

   if (check_wal_complete(start_tli, stop_tli, target_backup_data_path, wal_start, wal_stop))
   {
      goto error;
   }

   if (stop_tli > 1)
   {
      memset(wal_history_to, 0, sizeof(wal_history_to));
      memset(wal_history_from, 0, sizeof(wal_history_from));
      snprintf(wal_history_to, sizeof(wal_history_to), "%s" PG_WAL_DIR "%08x.history", target_backup_data_path, stop_tli);
      snprintf(wal_history_from, sizeof(wal_history_from), "%s%08x.history", wal_dir, stop_tli);
      pgmoneta_log_info("Try copying history file from %s to %s", wal_history_from, wal_history_to);
      if (!pgmoneta_exists(wal_history_from))
      {
         pgmoneta_log_warn("Unable to find history file %s", wal_history_from);
      }
      else
      {
         if (pgmoneta_copy_file(wal_history_from, wal_history_to, NULL))
         {
            pgmoneta_log_error("Failed to copy history file from %s to %s", wal_history_from, wal_history_to);
            goto error;
         }
         history_path = wal_history_from;
      }
   }

   if (build_wal_ranges(lsn_start, lsn_stop, start_tli, stop_tli, history_path, &wal_ranges))
   {
      pgmoneta_log_error("Failed to build the WAL range");
      goto error;
   }

   if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_WAL_RANGES, (uintptr_t)wal_ranges, ValueJSON))
   {
      pgmoneta_json_destroy(wal_ranges);
      goto error;
   }
   pgmoneta_log_info("Successfully built and added wal ranges to postgres manifest");
   ranges_added = true;

   return 0;
error:
   if (dir != NULL)
   {
      closedir(dir);
   }
   if (!ranges_added)
   {
      pgmoneta_json_destroy(wal_ranges);
   }
   return 1;
}

static int
check_wal_complete(uint32_t start_tli, uint32_t stop_tli, char* target_backup_data_path, char* wal_start, char* wal_stop)
{
   char path[MAX_PATH];
   char log_hex[9];
   char seg_hex[9];
   char* name = NULL;
   size_t segsize = 0;
   uint64_t segs_per_log = 0;
   uint64_t start_segno = 0;
   uint64_t stop_segno = 0;
   bool found = false;

   memset(path, 0, sizeof(path));
   snprintf(path, sizeof(path), "%s" PG_WAL_DIR "%s", target_backup_data_path, wal_start);
   segsize = pgmoneta_get_file_size(path);
   if (!pgmoneta_exists(path) || segsize == 0 || (segsize & (segsize - 1)) != 0)
   {
      pgmoneta_log_error("WAL segment %s is missing from the pgBackRest archive", wal_start);
      goto error;
   }

   segs_per_log = 0x100000000ULL / segsize;

   memset(log_hex, 0, sizeof(log_hex));
   memset(seg_hex, 0, sizeof(seg_hex));
   memcpy(log_hex, wal_start + 8, 8);
   memcpy(seg_hex, wal_start + 16, 8);
   start_segno = strtoull(log_hex, NULL, 16) * segs_per_log + strtoull(seg_hex, NULL, 16);
   memcpy(log_hex, wal_stop + 8, 8);
   memcpy(seg_hex, wal_stop + 16, 8);
   stop_segno = strtoull(log_hex, NULL, 16) * segs_per_log + strtoull(seg_hex, NULL, 16);

   for (uint64_t segno = start_segno; segno <= stop_segno; segno++)
   {
      found = false;
      for (uint32_t tli = start_tli; tli <= stop_tli && !found; tli++)
      {
         name = pgmoneta_wal_file_name(tli, segno, (int)segsize);
         memset(path, 0, sizeof(path));
         snprintf(path, sizeof(path), "%s" PG_WAL_DIR "%s", target_backup_data_path, name);
         found = pgmoneta_exists(path);
         if (!found && tli == stop_tli)
         {
            pgmoneta_log_error("WAL segment %s is missing from the pgBackRest archive", name);
         }
         free(name);
         name = NULL;
      }
      if (!found)
      {
         goto error;
      }
   }

   return 0;

error:
   return 1;
}

static int
write_backup_manifest(char* target_backup_data_path, struct json* pg_manifest)
{
   char* manifest_path = NULL;
   manifest_path = pgmoneta_format_and_append(manifest_path, "%sbackup_manifest", target_backup_data_path);
   pgmoneta_log_info("Writing backup manifest to %s", manifest_path);
   if (pgmoneta_write_postgresql_manifest(pg_manifest, manifest_path))
   {
      pgmoneta_log_error("Failed to write PostgreSQL manifest at %s", manifest_path);
      goto error;
   }
   free(manifest_path);
   return 0;
error:
   free(manifest_path);
   return 1;
}

static int
set_backup_info(char* target_backup_data_path, struct pgbackrest_backup_info* backup_info, struct pgbackrest_manifest* manifest, struct backup** backup)
{
   struct backup* bck = NULL;
   char* wal = NULL;
   struct art_iterator* iter = NULL;
   struct main_configuration* conf = NULL;

   conf = (struct main_configuration*)shmem;
   *backup = NULL;
   bck = calloc(1, sizeof(*bck));
   if (bck == NULL)
   {
      goto error;
   }

   bck->valid = VALID_TRUE;
   //TODO: handle tablespaces
   bck->number_of_tablespaces = 0;
   bck->compression = conf->compression_type;
   bck->encryption = conf->common.encryption;
   memcpy(bck->label, backup_info->target_backup_id, strlen(backup_info->target_backup_id));
   if (pgmoneta_read_wal(target_backup_data_path, &wal))
   {
      pgmoneta_log_error("Failed to get wal from %spg_wal/", target_backup_data_path);
      goto error;
   }
   memcpy(bck->wal, wal, strlen(wal));

   bck->restore_size = backup_info->restore_size;

   if (pgmoneta_art_iterator_create(manifest->files, &iter))
   {
      pgmoneta_log_error("Failed to create files interator");
      goto error;
   }
   while (pgmoneta_art_iterator_next(iter))
   {
      struct json* file = (struct json*)pgmoneta_value_data(iter->value);
      size_t size = (size_t)pgmoneta_json_get(file, "size");
      if (size > bck->biggest_file_size)
      {
         bck->biggest_file_size = size;
      }
   }
   bck->major_version = manifest->db_version;
   //TODO: handle minor version
   bck->keep = false;
   sscanf(backup_info->lsn_start, "%X/%X", &bck->start_lsn_hi32, &bck->start_lsn_lo32);
   sscanf(backup_info->lsn_stop, "%X/%X", &bck->end_lsn_hi32, &bck->end_lsn_lo32);
   if (get_current_timeline(backup_info->archive_start, &bck->start_timeline))
   {
      pgmoneta_log_error("Failed to extract current timeline from %s", backup_info->archive_start);
      goto error;
   }

   if (get_current_timeline(backup_info->archive_stop, &bck->end_timeline))
   {
      pgmoneta_log_error("Failed to extract current timeline from %s", backup_info->archive_stop);
      goto error;
   }
   bck->type = TYPE_FULL;

   *backup = bck;

   pgmoneta_art_iterator_destroy(iter);
   free(wal);
   return 0;
error:
   free(bck);
   pgmoneta_art_iterator_destroy(iter);
   free(wal);
   return 1;
}

static int
get_current_timeline(char* wal_name, uint32_t* tli)
{
   uint32_t t = 0;
   char wal[9];
   if (!pgmoneta_is_wal_file(wal_name))
   {
      pgmoneta_log_error("%s is not a valid wal segment name", wal_name);
      goto error;
   }
   memset(wal, 0, sizeof(wal));
   memcpy(wal, wal_name, 8);
   t = (uint32_t)strtoul(wal, NULL, 16);

   *tli = t;
   return 0;
error:
   return 1;
}

static int
build_wal_ranges(char* lsn_start, char* lsn_stop, uint32_t start_tli, uint32_t stop_tli, char* history_path, struct json** wal_ranges)
{
   struct json* ranges = NULL;
   struct json* range = NULL;
   char* cur_lsn = NULL;
   struct deque* switch_points = NULL;
   struct timeline_history* entry = NULL;
   struct deque_iterator* iter = NULL;

   pgmoneta_json_create(&ranges);

   if (start_tli != stop_tli)
   {
      if (history_path == NULL || !pgmoneta_exists(history_path))
      {
         pgmoneta_log_error("Failed to find the corresponding history to build WAL ranges at %s", history_path);
         goto error;
      }
      if (read_history(history_path, &switch_points))
      {
         pgmoneta_log_error("Failed to read history at %s", history_path);
         goto error;
      }

      if (pgmoneta_deque_iterator_create(switch_points, &iter))
      {
         pgmoneta_log_error("Failed to create deque iterator for switch points");
         goto error;
      }

      cur_lsn = lsn_start;
      while (pgmoneta_deque_iterator_next(iter))
      {
         entry = (struct timeline_history*)pgmoneta_value_data(iter->value);
         if (entry->tli < start_tli)
         {
            continue;
         }
         if (wal_range_create(entry->tli, cur_lsn, entry->lsn, &range))
         {
            pgmoneta_log_error("Failed to create WAL range");
            goto error;
         }
         pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON);
         range = NULL;
         cur_lsn = entry->lsn;
      }
      if (wal_range_create(stop_tli, cur_lsn, lsn_stop, &range))
      {
         pgmoneta_log_error("Failed to create WAL range");
         goto error;
      }
      pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON);
      range = NULL;
   }
   else
   {
      if (wal_range_create(start_tli, lsn_start, lsn_stop, &range))
      {
         pgmoneta_log_error("Failed to create WAL range");
         goto error;
      }
      pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON);
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(switch_points);
   *wal_ranges = ranges;
   return 0;
error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(switch_points);
   pgmoneta_json_destroy(ranges);
   return 1;
}

static int
read_history(char* history_path, struct deque** switch_points)
{
   struct deque* sp = NULL;
   FILE* file = NULL;
   char line[1024];
   if (pgmoneta_fopen_secure(history_path, "r", &file))
   {
      pgmoneta_log_error("Failed to read history file %s", history_path);
      goto error;
   }

   while (fgets(line, sizeof(line), file) != NULL)
   {
      char* ptr = line;
      uint32_t timeline;
      uint32_t high;
      uint32_t low;
      struct timeline_history* entry = NULL;
      while (isspace((unsigned char)(*ptr)))
      {
         ptr++;
      }

      if (*ptr == '#' || *ptr == '\0')
      {
         continue;
      }
      if (sscanf(ptr, "%u\t%X/%08X", &timeline, &high, &low) != 3)
      {
         pgmoneta_log_error("Failed to parse line %s", ptr);
         goto error;
      }
      if (timeline_history_create(&entry))
      {
         pgmoneta_log_error("Failed to create timeline history entry");
         goto error;
      }
      entry->tli = timeline;
      snprintf(entry->lsn, sizeof(entry->lsn), "%X/%08X", high, low);
      pgmoneta_deque_add(sp, NULL, (uintptr_t)entry, ValueMem);
   }

   *switch_points = sp;
   return 0;
error:
   pgmoneta_deque_destroy(sp);
   return 1;
}

static int
timeline_history_create(struct timeline_history** entry)
{
   struct timeline_history* e = NULL;
   e = malloc(sizeof(struct timeline_history));
   if (e == NULL)
   {
      return 1;
   }
   memset(e, 0, sizeof(struct timeline_history));
   *entry = e;

   return 0;
}

static int
wal_range_create(uint32_t tli, char* start_lsn, char* stop_lsn, struct json** range)
{
   struct json* r = NULL;
   *range = NULL;
   if (pgmoneta_json_create(&r))
   {
      pgmoneta_log_error("Failed to create range json");
      goto error;
   }
   if (pgmoneta_json_put(r, "Timeline", (uintptr_t)tli, ValueUInt32))
   {
      pgmoneta_log_error("Failed to put timeline");
      goto error;
   }
   if (pgmoneta_json_put(r, "Start-LSN", (uintptr_t)start_lsn, ValueString))
   {
      pgmoneta_log_error("Failed to put start LSN");
      goto error;
   }
   if (pgmoneta_json_put(r, "End-LSN", (uintptr_t)stop_lsn, ValueString))
   {
      pgmoneta_log_error("Failed to put end LSN");
      goto error;
   }
   *range = r;
   return 0;
error:
   pgmoneta_json_destroy(r);
   return 1;
}

static int
add_pg_manifest_info(struct pgbackrest_manifest* manifest, struct json* pg_manifest)
{
   if (manifest == NULL || pg_manifest == NULL)
   {
      pgmoneta_log_error("Invalid input for add_pg_manifest_info");
      goto error;
   }
   if (manifest->db_version < 13)
   {
      pgmoneta_log_error("manifest is not supported for postgres version below 13");
      goto error;
   }
   if (manifest->db_version < 17)
   {
      if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_VERSION, 1, ValueUInt32))
      {
         pgmoneta_log_error("Failed to put manifest version");
         goto error;
      }
   }
   else
   {
      if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_VERSION, 2, ValueUInt32))
      {
         pgmoneta_log_error("Failed to put manifest version");
         goto error;
      }
      if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_SYS_IDENTIFIER, manifest->db_system_id, ValueUInt64))
      {
         pgmoneta_log_error("Failed to put system identifier");
         goto error;
      }
   }

   return 0;
error:
   return 1;
}

static int
get_and_set_file_manifest(struct art* manifests, struct pgbackrest_backup_info* backup, char* reference_backup_id, char* target_data_dir, char* relative_path, struct pgbackrest_manifest* manifest, struct json* pg_manifest, struct csv_writer* writer)
{
   char* file_path = NULL;
   struct json* file = NULL;
   struct json* pg_file = NULL;
   struct json* pg_files = NULL;
   time_t timestamp;
   struct manifest_files* ref_files = NULL;
   char* info[MANIFEST_COLUMN_COUNT];

   if (backup == NULL)
   {
      goto error;
   }

   pg_files = (struct json*)pgmoneta_json_get(pg_manifest, MANIFEST_KEY_FILES);
   if (pg_files == NULL)
   {
      if (insert_manifest_files(manifests, backup->backup_id, &pg_files))
      {
         pgmoneta_log_error("Failed to put files into manifest cache");
         goto error;
      }
      if (pgmoneta_json_put(pg_manifest, MANIFEST_KEY_FILES, (uintptr_t)pg_files, ValueJSONRef))
      {
         pgmoneta_log_error("Failed to put files into manifest");
         goto error;
      }
   }

   if (reference_backup_id != NULL)
   {
      ref_files = (struct manifest_files*)pgmoneta_art_search(manifests, reference_backup_id);
      if (ref_files == NULL)
      {
         pgmoneta_log_error("failed to get backup %s", reference_backup_id);
         goto error;
      }
      pg_file = find_manifest_file(ref_files, relative_path);
      if (pg_file == NULL)
      {
         pgmoneta_log_error("Failed to find referenced file manifest %s in backup %s", relative_path, reference_backup_id);
         goto error;
      }
      if (pgmoneta_json_append(pg_files, (uintptr_t)pg_file, ValueJSONRef))
      {
         pgmoneta_log_error("Failed to add file to file array: %s", relative_path);
         goto error;
      }
   }
   else
   {
      file = (struct json*)pgmoneta_art_search(manifest->files, relative_path);
      if (file == NULL)
      {
         pgmoneta_log_error("Failed to find %s inside manifest", relative_path);
         goto error;
      }
      timestamp = (time_t)pgmoneta_json_get(file, "timestamp");
      if (timestamp == 0)
      {
         pgmoneta_log_error("Failed to find timestamp inside file manifest %s", relative_path);
         goto error;
      }

      file_path = pgmoneta_format_and_append(file_path, "%s%s/data/%s", target_data_dir, backup->target_backup_id, relative_path);

      //TODO: relative path might not be the manifest path for table spaces, need to handle differently
      if (pgmoneta_get_file_manifest(file_path, relative_path, timestamp, &pg_file))
      {
         pgmoneta_log_error("Failed to get manifest of file %s", file_path);
         goto error;
      }
      if (pgmoneta_json_append(pg_files, (uintptr_t)pg_file, ValueJSON))
      {
         pgmoneta_log_error("Failed to add file to file array: %s", relative_path);
         goto error;
      }
   }

   //TODO: relative path might not be the manifest path for table spaces, need to handle differently
   info[MANIFEST_PATH_INDEX] = relative_path;
   info[MANIFEST_CHECKSUM_INDEX] = (char*)pgmoneta_json_get(pg_file, MANIFEST_FILE_KEY_CHECKSUM);
   pgmoneta_csv_write(writer, MANIFEST_COLUMN_COUNT, info);

   free(file_path);
   return 0;
error:
   free(file_path);
   return 1;
}

static int
insert_manifest_files(struct art* manifests, char* backup_id, struct json** files)
{
   struct manifest_files* mf = NULL;
   struct value_config vc = {.destroy_data = &manifest_files_destroy_cb,
                             .to_string = NULL};

   mf = (struct manifest_files*)calloc(1, sizeof(struct manifest_files));
   if (mf == NULL)
   {
      goto error;
   }

   if (pgmoneta_json_create(&mf->files))
   {
      goto error;
   }

   if (pgmoneta_art_insert_with_config(manifests, backup_id, (uintptr_t)mf, &vc))
   {
      goto error;
   }

   *files = mf->files;
   return 0;
error:
   manifest_files_destroy_cb((uintptr_t)mf);
   return 1;
}

static void
manifest_files_destroy_cb(uintptr_t data)
{
   struct manifest_files* mf = (struct manifest_files*)data;

   if (mf == NULL)
   {
      return;
   }

   pgmoneta_art_destroy(mf->index);
   pgmoneta_json_destroy(mf->files);
   free(mf);
}

static struct json*
find_manifest_file(struct manifest_files* mf, char* relative_path)
{
   struct json_iterator* iter = NULL;

   // a referenced backup is already fully migrated, so the index never goes stale
   if (mf->index == NULL)
   {
      if (pgmoneta_art_create(&mf->index))
      {
         goto error;
      }
      if (pgmoneta_json_iterator_create(mf->files, &iter))
      {
         goto error;
      }
      while (pgmoneta_json_iterator_next(iter))
      {
         struct json* file = (struct json*)pgmoneta_value_data(iter->value);
         char* path = (char*)pgmoneta_json_get(file, MANIFEST_FILE_KEY_PATH);

         // ValueRef: the entries stay owned by mf->files
         if (path != NULL && !pgmoneta_art_contains_key(mf->index, path) &&
             pgmoneta_art_insert(mf->index, path, (uintptr_t)file, ValueRef))
         {
            goto error;
         }
      }
      pgmoneta_json_iterator_destroy(iter);
   }

   return (struct json*)pgmoneta_art_search(mf->index, relative_path);
error:
   pgmoneta_json_iterator_destroy(iter);
   pgmoneta_art_destroy(mf->index);
   mf->index = NULL;
   return NULL;
}

static int
link_backups(char* data_dir, struct pgbackrest_backup_info* from_bck, struct pgbackrest_backup_info* to_bck)
{
   char* from = NULL;
   char* to = NULL;
   char* from_manifest = NULL;
   char* to_manifest = NULL;
   struct art* deleted_files = NULL;
   struct art* changed_files = NULL;
   struct art* added_files = NULL;

   from = pgmoneta_format_and_append(from, "%s%s/data/", data_dir, from_bck->target_backup_id);
   to = pgmoneta_format_and_append(to, "%s%s/data/", data_dir, to_bck->target_backup_id);

   from_manifest = pgmoneta_format_and_append(from_manifest, "%s%s/backup.manifest", data_dir, from_bck->target_backup_id);
   to_manifest = pgmoneta_format_and_append(to_manifest, "%s%s/backup.manifest", data_dir, to_bck->target_backup_id);

   if (pgmoneta_compare_manifests(to_manifest, from_manifest, &deleted_files, &changed_files, &added_files))
   {
      pgmoneta_log_error("Failed to compare manifest from %s to %s", from_manifest, to_manifest);
      goto error;
   }
   if (pgmoneta_link_manifest(from, to, from, changed_files, added_files, NULL, false))
   {
      pgmoneta_log_error("Failed to link manifest from %s to %s", from, to);
      goto error;
   }

   free(from);
   free(to);
   free(from_manifest);
   free(to_manifest);
   pgmoneta_art_destroy(changed_files);
   pgmoneta_art_destroy(added_files);
   pgmoneta_art_destroy(deleted_files);

   return 0;

error:
   free(from);
   free(to);
   free(from_manifest);
   free(to_manifest);
   pgmoneta_art_destroy(changed_files);
   pgmoneta_art_destroy(added_files);
   pgmoneta_art_destroy(deleted_files);
   return 1;
}
static int
parse_references(char* value, struct pgbackrest_manifest* manifest)
{
   char* copy = NULL;
   char* token = NULL;
   char* saveptr = NULL;
   size_t length = strlen(value);

   if (length < 2 || value[0] != '"' || value[length - 1] != '"')
   {
      goto error;
   }

   copy = strndup(value + 1, length - 2);
   if (copy == NULL)
   {
      goto error;
   }

   token = strtok_r(copy, ",", &saveptr);
   while (token != NULL)
   {
      char** references = realloc(manifest->references, (manifest->number_of_references + 1) * sizeof(char*));
      if (references == NULL)
      {
         goto error;
      }
      manifest->references = references;
      manifest->references[manifest->number_of_references] = strdup(token);
      if (manifest->references[manifest->number_of_references] == NULL)
      {
         goto error;
      }
      manifest->number_of_references++;
      token = strtok_r(NULL, ",", &saveptr);
   }

   free(copy);
   return 0;
error:
   free(copy);
   return 1;
}

static int
read_repo_range(char* path, uint64_t offset, uint64_t size, unsigned char** data)
{
   FILE* file = NULL;
   unsigned char* buffer = NULL;

   *data = NULL;

   buffer = malloc(size > 0 ? size : 1);
   if (buffer == NULL)
   {
      pgmoneta_log_error("Failed to allocate %" PRIu64 " bytes for %s", size, path);
      goto error;
   }

   if (pgmoneta_fopen_secure(path, "r", &file))
   {
      pgmoneta_log_error("Failed to open %s: %s", path, strerror(errno));
      errno = 0;
      goto error;
   }

   if (fseeko(file, (off_t)offset, SEEK_SET) != 0 || fread(buffer, 1, size, file) != size)
   {
      pgmoneta_log_error("Failed to read %" PRIu64 " bytes at offset %" PRIu64 " from %s", size, offset, path);
      goto error;
   }

   fclose(file);
   *data = buffer;
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }
   free(buffer);
   return 1;
}

static int
decrypt_repo_data(struct pgbackrest_manifest* manifest, bool raw, unsigned char* in, size_t in_size, unsigned char** out, size_t* out_size)
{
   *out = NULL;
   *out_size = 0;

   if (manifest->backup_password == NULL || strlen(manifest->backup_password) == 0)
   {
      *out = malloc(in_size > 0 ? in_size : 1);
      if (*out == NULL)
      {
         return 1;
      }
      memcpy(*out, in, in_size);
      *out_size = in_size;
      return 0;
   }

   return pgmoneta_cbc_decrypt_salted_buffer(CBC_DIGEST_DEFAULT, raw,
                                             (unsigned char*)manifest->backup_password,
                                             strlen(manifest->backup_password),
                                             in, in_size, out, out_size);
}

static int
decompress_buffer(int compression, unsigned char* in, size_t in_size, unsigned char* out, size_t out_size)
{
   switch (compression)
   {
      case COMPRESSION_NONE:
         if (in_size != out_size)
         {
            goto error;
         }
         memcpy(out, in, in_size);
         break;
      case COMPRESSION_CLIENT_GZIP:
      {
         z_stream stream;
         int ret;

         memset(&stream, 0, sizeof(stream));
         // 15 + 32 accepts both gzip and the zlib stream of raw bundles
         if (inflateInit2(&stream, 15 + 32) != Z_OK)
         {
            goto error;
         }
         stream.next_in = in;
         stream.avail_in = (uInt)in_size;
         stream.next_out = out;
         stream.avail_out = (uInt)out_size;
         ret = inflate(&stream, Z_FINISH);
         inflateEnd(&stream);
         if (ret != Z_STREAM_END || stream.total_out != out_size)
         {
            goto error;
         }
         break;
      }
      case COMPRESSION_CLIENT_ZSTD:
      {
         size_t ret = ZSTD_decompress(out, out_size, in, in_size);
         if (ZSTD_isError(ret) || ret != out_size)
         {
            goto error;
         }
         break;
      }
      case COMPRESSION_CLIENT_LZ4:
      {
         LZ4F_dctx* dctx = NULL;
         size_t in_pos = 0;
         size_t out_pos = 0;
         size_t ret = 1;

         if (LZ4F_isError(LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION)))
         {
            goto error;
         }
         while (ret != 0 && in_pos < in_size)
         {
            size_t src = in_size - in_pos;
            size_t dst = out_size - out_pos;

            ret = LZ4F_decompress(dctx, out + out_pos, &dst, in + in_pos, &src, NULL);
            if (LZ4F_isError(ret))
            {
               LZ4F_freeDecompressionContext(dctx);
               goto error;
            }
            in_pos += src;
            out_pos += dst;
         }
         LZ4F_freeDecompressionContext(dctx);
         if (ret != 0 || out_pos != out_size)
         {
            goto error;
         }
         break;
      }
      case COMPRESSION_CLIENT_BZIP2:
      {
         unsigned int dest_size = (unsigned int)out_size;
         if (BZ2_bzBuffToBuffDecompress((char*)out, &dest_size, (char*)in, (unsigned int)in_size, 0, 0) != BZ_OK ||
             dest_size != out_size)
         {
            goto error;
         }
         break;
      }
      default:
         goto error;
   }

   return 0;
error:
   pgmoneta_log_error("Failed to decompress %zu bytes into %zu bytes", in_size, out_size);
   return 1;
}

static int
decode_repo_data(struct pgbackrest_manifest* manifest, bool raw, unsigned char* in, size_t in_size, size_t out_size, unsigned char** out)
{
   unsigned char* plain = NULL;
   size_t plain_size = 0;
   unsigned char* result = NULL;

   *out = NULL;

   if (decrypt_repo_data(manifest, raw, in, in_size, &plain, &plain_size))
   {
      pgmoneta_log_error("Failed to decrypt %zu bytes of repository data", in_size);
      goto error;
   }

   result = malloc(out_size > 0 ? out_size : 1);
   if (result == NULL)
   {
      goto error;
   }

   if (decompress_buffer(manifest->compression, plain, plain_size, result, out_size))
   {
      goto error;
   }

   free(plain);
   *out = result;
   return 0;
error:
   free(plain);
   free(result);
   return 1;
}

static int
extract_bundled_file(struct pgbackrest_manifest* manifest, char* source_dir, char* label, struct json* file_info, char* target_file_path)
{
   char* bundle_path = NULL;
   unsigned char* data = NULL;
   unsigned char* content = NULL;
   uint64_t bundle_id = (uint64_t)pgmoneta_json_get(file_info, "bni");
   uint64_t offset = (uint64_t)pgmoneta_json_get(file_info, "bno");
   uint64_t size = (uint64_t)pgmoneta_json_get(file_info, "size");
   uint64_t repo_size = size;
   FILE* file = NULL;

   if (pgmoneta_json_contains_key(file_info, "repo-size"))
   {
      repo_size = (uint64_t)pgmoneta_json_get(file_info, "repo-size");
   }

   bundle_path = pgmoneta_format_and_append(bundle_path, "%s%s/bundle/%" PRIu64, source_dir, label, bundle_id);

   if (read_repo_range(bundle_path, offset, repo_size, &data))
   {
      goto error;
   }

   if (decode_repo_data(manifest, manifest->bundle_raw || pgmoneta_json_contains_key(file_info, "bi"), data, repo_size, size, &content))
   {
      pgmoneta_log_error("Failed to decode %" PRIu64 " bytes at offset %" PRIu64 " in %s", repo_size, offset, bundle_path);
      goto error;
   }

   if (pgmoneta_fopen_secure(target_file_path, "w", &file) || fwrite(content, 1, size, file) != size)
   {
      pgmoneta_log_error("Failed to write %s", target_file_path);
      goto error;
   }

   fclose(file);
   free(bundle_path);
   free(data);
   free(content);
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }
   free(bundle_path);
   free(data);
   free(content);
   return 1;
}

static int
read_varint(unsigned char* buffer, size_t size, size_t* pos, uint64_t* value)
{
   uint64_t result = 0;

   for (int i = 0; i < 10; i++)
   {
      unsigned char byte;

      if (*pos >= size)
      {
         return 1;
      }
      byte = buffer[(*pos)++];
      result |= (uint64_t)(byte & 0x7f) << (7 * i);
      if ((byte & 0x80) == 0)
      {
         *value = result;
         return 0;
      }
   }

   return 1;
}

static int
read_block_map(unsigned char* map, size_t map_size, size_t block_size, size_t checksum_size, struct block_map_item** items, size_t* number_of_items)
{
   struct block_map_item* result = NULL;
   size_t count = 0;
   struct block_map_item* refs = NULL;
   size_t number_of_refs = 0;
   size_t pos = 0;
   uint64_t flags = 0;
   int64_t size_last = 0;
   bool reference_continue = false;
   uint64_t reference_encoded = 0;

   *items = NULL;
   *number_of_items = 0;

   if (read_varint(map, map_size, &pos, &flags) || (flags & 1) != 0)
   {
      pgmoneta_log_error("Unsupported block map version");
      goto error;
   }

   do
   {
      struct block_map_item item;
      struct block_map_item* ref = NULL;
      bool first = true;

      memset(&item, 0, sizeof(item));

      if (read_varint(map, map_size, &pos, &reference_encoded))
      {
         goto error;
      }
      item.reference = (unsigned int)(reference_encoded >> 3);

      for (size_t i = 0; i < number_of_refs; i++)
      {
         if (refs[i].reference == item.reference)
         {
            ref = &refs[i];
            break;
         }
      }

      if (ref == NULL)
      {
         struct block_map_item* new_refs = NULL;

         if ((reference_encoded & 2) && read_varint(map, map_size, &pos, &item.bundle_id))
         {
            goto error;
         }
         if ((reference_encoded & 4) && read_varint(map, map_size, &pos, &item.offset))
         {
            goto error;
         }
         item.super_block_size = block_size;

         new_refs = realloc(refs, (number_of_refs + 1) * sizeof(struct block_map_item));
         if (new_refs == NULL)
         {
            goto error;
         }
         refs = new_refs;
         ref = &refs[number_of_refs++];
         memset(ref, 0, sizeof(*ref));
         ref->reference = item.reference;
         ref->super_block_size = item.super_block_size;
         ref->bundle_id = item.bundle_id;
         ref->offset = item.offset;
      }
      else
      {
         item.super_block_size = ref->super_block_size;
         item.bundle_id = ref->bundle_id;

         if (reference_encoded & 2)
         {
            item.offset = ref->offset;
            item.size = ref->size;
            reference_continue = true;
         }
         else
         {
            uint64_t gap = 0;

            item.offset = ref->offset + ref->size;
            if ((reference_encoded & 4) && read_varint(map, map_size, &pos, &gap))
            {
               goto error;
            }
            item.offset += gap;
            ref->offset = item.offset;
         }
      }

      do
      {
         uint64_t super_block_encoded = 0;
         uint64_t block_total = 0;

         if (reference_continue)
         {
            if (reference_encoded & 4)
            {
               super_block_encoded = 1;
            }
            super_block_encoded |= 4;
            reference_continue = false;
         }
         else
         {
            if (read_varint(map, map_size, &pos, &super_block_encoded))
            {
               goto error;
            }

            item.size = super_block_encoded >> 3;
            if (size_last != 0)
            {
               item.size = (uint64_t)((int64_t)((item.size >> 1) ^ (~(item.size & 1) + 1)) + size_last);
            }

            if (super_block_encoded & 2)
            {
               uint64_t super_block_size_encoded = 0;
               uint64_t remainder = 0;

               if (read_varint(map, map_size, &pos, &super_block_size_encoded))
               {
                  goto error;
               }
               item.super_block_size = (super_block_size_encoded >> 1) * block_size;
               if (super_block_size_encoded & 1)
               {
                  if (read_varint(map, map_size, &pos, &remainder))
                  {
                     goto error;
                  }
                  item.super_block_size += remainder;
               }
               ref->super_block_size = item.super_block_size;
            }

            if (first)
            {
               ref->offset = item.offset;
            }
            else
            {
               ref->offset += (uint64_t)size_last;
            }
            ref->size = item.size;
            ref->block = 0;
         }

         size_last = (int64_t)item.size;
         first = false;

         if (super_block_encoded & 4)
         {
            uint64_t block_total_encoded = 0;

            if (read_varint(map, map_size, &pos, &block_total_encoded))
            {
               goto error;
            }
            block_total = (block_total_encoded >> 1) + 1;
            if (block_total_encoded & 1)
            {
               uint64_t block_offset = 0;

               if (read_varint(map, map_size, &pos, &block_offset))
               {
                  goto error;
               }
               ref->block += block_offset;
            }
         }
         else
         {
            block_total = item.super_block_size / block_size + (item.super_block_size % block_size == 0 ? 0 : 1);
         }

         for (uint64_t i = 0; i < block_total; i++)
         {
            struct block_map_item* new_result = NULL;

            if (pos + checksum_size > map_size)
            {
               goto error;
            }
            pos += checksum_size;

            new_result = realloc(result, (count + 1) * sizeof(struct block_map_item));
            if (new_result == NULL)
            {
               goto error;
            }
            result = new_result;
            item.block = ref->block + i;
            result[count++] = item;
         }

         ref->block += block_total;
         item.offset += item.size;

         if (super_block_encoded & 1)
         {
            break;
         }
      }
      while (true);
   }
   while ((reference_encoded & 1) == 0);

   free(refs);
   *items = result;
   *number_of_items = count;
   return 0;
error:
   pgmoneta_log_error("Failed to read block map");
   free(refs);
   free(result);
   return 1;
}

static int
restore_block_incremental_file(struct pgbackrest_manifest* manifest, char* source_dir, char* label, char* relative_path, struct json* file_info, char* target_file_path)
{
   char* path = NULL;
   unsigned char* data = NULL;
   unsigned char* map = NULL;
   size_t map_size = 0;
   unsigned char* super_block = NULL;
   struct block_map_item* items = NULL;
   size_t number_of_items = 0;
   struct block_map_item* current = NULL;
   FILE* file = NULL;
   uint64_t written = 0;
   uint64_t size = (uint64_t)pgmoneta_json_get(file_info, "size");
   uint64_t repo_size = size;
   uint64_t offset = 0;
   uint64_t map_length = (uint64_t)pgmoneta_json_get(file_info, "bim");
   size_t block_size = (size_t)pgmoneta_json_get(file_info, "bi") * PGBACKREST_BLOCK_SIZE_UNIT;
   size_t checksum_size = PGBACKREST_CHECKSUM_SIZE;

   if (pgmoneta_json_contains_key(file_info, "repo-size"))
   {
      repo_size = (uint64_t)pgmoneta_json_get(file_info, "repo-size");
   }
   if (pgmoneta_json_contains_key(file_info, "bic"))
   {
      checksum_size = (size_t)pgmoneta_json_get(file_info, "bic");
   }
   if (pgmoneta_json_contains_key(file_info, "bni"))
   {
      offset = (uint64_t)pgmoneta_json_get(file_info, "bno");
      path = pgmoneta_format_and_append(path, "%s%s/bundle/%" PRIu64, source_dir, label, (uint64_t)pgmoneta_json_get(file_info, "bni"));
   }
   else
   {
      path = pgmoneta_format_and_append(path, "%s%s/pg_data/%s%s", source_dir, label, relative_path, PGBACKREST_BLOCK_INCR_EXT);
   }

   if (block_size == 0 || map_length == 0 || map_length > repo_size)
   {
      pgmoneta_log_error("Invalid block incremental info for %s", relative_path);
      goto error;
   }

   if (read_repo_range(path, offset + repo_size - map_length, map_length, &data))
   {
      goto error;
   }

   if (decrypt_repo_data(manifest, true, data, map_length, &map, &map_size))
   {
      pgmoneta_log_error("Failed to decrypt block map of %s", relative_path);
      goto error;
   }

   if (read_block_map(map, map_size, block_size, checksum_size, &items, &number_of_items))
   {
      pgmoneta_log_error("Failed to read block map of %s", relative_path);
      goto error;
   }

   if (pgmoneta_fopen_secure(target_file_path, "w", &file))
   {
      pgmoneta_log_error("Failed to open %s", target_file_path);
      goto error;
   }

   for (size_t i = 0; i < number_of_items; i++)
   {
      struct block_map_item* item = &items[i];
      uint64_t start = item->block * block_size;
      uint64_t length = 0;

      if (current == NULL || current->reference != item->reference || current->bundle_id != item->bundle_id ||
          current->offset != item->offset)
      {
         char* label_ref = NULL;
         unsigned char* raw = NULL;

         if (item->reference >= (unsigned int)manifest->number_of_references)
         {
            pgmoneta_log_error("Block map reference %u out of range for %s", item->reference, relative_path);
            goto error;
         }
         label_ref = manifest->references[item->reference];

         free(path);
         path = NULL;
         if (item->bundle_id != 0)
         {
            path = pgmoneta_format_and_append(path, "%s%s/bundle/%" PRIu64, source_dir, label_ref, item->bundle_id);
         }
         else
         {
            path = pgmoneta_format_and_append(path, "%s%s/pg_data/%s%s", source_dir, label_ref, relative_path, PGBACKREST_BLOCK_INCR_EXT);
         }

         free(super_block);
         super_block = NULL;
         if (read_repo_range(path, item->offset, item->size, &raw))
         {
            goto error;
         }
         if (decode_repo_data(manifest, true, raw, item->size, item->super_block_size, &super_block))
         {
            pgmoneta_log_error("Failed to decode super block at offset %" PRIu64 " in %s", item->offset, path);
            free(raw);
            goto error;
         }
         free(raw);
         current = item;
      }

      if (start >= item->super_block_size)
      {
         pgmoneta_log_error("Block %" PRIu64 " is outside its super block in %s", item->block, relative_path);
         goto error;
      }
      length = item->super_block_size - start < block_size ? item->super_block_size - start : block_size;

      if (fwrite(super_block + start, 1, length, file) != length)
      {
         pgmoneta_log_error("Failed to write %s", target_file_path);
         goto error;
      }
      written += length;
   }

   if (written != size)
   {
      pgmoneta_log_error("Rebuilt %s has %" PRIu64 " bytes, expected %" PRIu64, relative_path, written, size);
      goto error;
   }

   fclose(file);
   free(path);
   free(data);
   free(map);
   free(super_block);
   free(items);
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }
   free(path);
   free(data);
   free(map);
   free(super_block);
   free(items);
   return 1;
}
