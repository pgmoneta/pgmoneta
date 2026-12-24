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

/* pgmoneta */
#include <pgmoneta.h>
#include <art.h>
#include <utils.h>
#include <csv.h>
#include <json.h>
#include <logging.h>
#include <manifest.h>
#include <progress.h>
#include <security.h>
#include <workers.h>

/* system */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct timeline_history
{
   uint32_t tli;
   // max lsn is FFFFFFFF/FFFFFFFF which takes 17 bytes
   char lsn[18];
};

static int read_history(char* history_path, struct deque** switch_points);
static int timeline_history_create(struct timeline_history** entry);
static int wal_range_create(uint32_t tli, char* start_lsn, char* stop_lsn, struct json** range);

static int
build_deque(struct deque* deque, struct csv_reader* reader, char** f);

static int
build_tree(struct art* tree, struct csv_reader* reader, char** f);

static void
do_file_manifest(struct worker_common* wc);

static int
file_manifest_task(struct worker_input* wi);

static int
dispatch_manifest_tasks(int server, char* source_dir, char* rel_path, struct workers* workers, struct deque* all_deque);

int
pgmoneta_manifest_checksum_verify(char* root, struct art* file_checksums, struct art* file_sizes)
{
   char manifest_path[MAX_PATH];
   char* key_path[1] = {"Files"};
   struct json_reader* reader = NULL;
   struct json* file = NULL;

   if (file_sizes == NULL || file_checksums == NULL)
   {
      goto error;
   }

   memset(manifest_path, 0, MAX_PATH);
   if (pgmoneta_ends_with(root, "/"))
   {
      pgmoneta_snprintf(manifest_path, MAX_PATH, "%s%s", root, "backup_manifest");
   }
   else
   {
      pgmoneta_snprintf(manifest_path, MAX_PATH, "%s/%s", root, "backup_manifest");
   }
   if (pgmoneta_json_reader_init(manifest_path, &reader))
   {
      goto error;
   }
   if (pgmoneta_json_locate(reader, key_path, 1))
   {
      pgmoneta_log_error("cannot locate files array in manifest %s", manifest_path);
      goto error;
   }
   while (pgmoneta_json_next_array_item(reader, &file))
   {
      char* file_path = NULL;
      size_t file_size = 0;
      size_t file_size_manifest = 0;
      char* hash = NULL;
      char* checksum = NULL;

      file_path = (char*)pgmoneta_json_get(file, "Path");

      file_size = (size_t)pgmoneta_art_search(file_sizes, file_path);
      file_size_manifest = (int64_t)pgmoneta_json_get(file, "Size");
      if (file_size != file_size_manifest)
      {
         pgmoneta_log_error("File size mismatch, path: %s. getting %lu, should be %lu", file_path, file_size, file_size_manifest);
         goto error;
      }
      hash = (char*)pgmoneta_art_search(file_checksums, file_path);
      checksum = (char*)pgmoneta_json_get(file, "Checksum");
      if (!pgmoneta_compare_string(hash, checksum))
      {
         pgmoneta_log_error("File checksum mismatch, path: %s. getting %s, should be %s", file_path, hash, checksum);
         goto error;
      }
      pgmoneta_json_destroy(file);
      file = NULL;
   }
   if (reader->state != ArrayEnd)
   {
      pgmoneta_log_error("Could not read the files array in manifest %s", manifest_path);
      goto error;
   }
   pgmoneta_json_reader_close(reader);
   pgmoneta_json_destroy(file);
   return 0;

error:
   pgmoneta_json_reader_close(reader);
   pgmoneta_json_destroy(file);
   return 1;
}

int
pgmoneta_compare_manifests(char* old_manifest, char* new_manifest, struct art** deleted_files, struct art** changed_files, struct art** added_files)
{
   struct csv_reader* r1 = NULL;
   char** f1 = NULL;
   struct csv_reader* r2 = NULL;
   char** f2 = NULL;
   struct art* deleted = NULL;
   struct art* changed = NULL;
   struct art* added = NULL;
   char* checksum = NULL;
   int cols = 0;
   bool manifest_changed = false;
   struct art* tree = NULL;
   struct deque* que = NULL;
   struct deque_iterator* iter = NULL;

   *deleted_files = NULL;
   *changed_files = NULL;
   *added_files = NULL;

   pgmoneta_deque_create(false, &que);

   pgmoneta_art_create(&deleted);
   pgmoneta_art_create(&added);
   pgmoneta_art_create(&changed);

   if (pgmoneta_csv_reader_init(old_manifest, &r1))
   {
      goto error;
   }

   if (pgmoneta_csv_reader_init(new_manifest, &r2))
   {
      goto error;
   }

   while (pgmoneta_csv_next_row(r1, &cols, &f1))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("Incorrect number of columns in manifest file");
         free(f1);
         goto error;
      }
      // build left chunk into a deque
      if (build_deque(que, r1, f1))
      {
         goto error;
      }
      while (pgmoneta_csv_next_row(r2, &cols, &f2))
      {
         if (cols != MANIFEST_COLUMN_COUNT)
         {
            pgmoneta_log_error("Incorrect number of columns in manifest file");
            free(f2);
            goto error;
         }
         // build every right chunk into an ART
         pgmoneta_art_create(&tree);
         if (build_tree(tree, r2, f2))
         {
            goto error;
         }
         pgmoneta_deque_iterator_create(que, &iter);
         while (pgmoneta_deque_iterator_next(iter))
         {
            checksum = (char*)pgmoneta_art_search(tree, iter->tag);
            if (checksum != NULL)
            {
               if (pgmoneta_compare_string((char*)pgmoneta_value_data(iter->value), checksum))
               {
                  // not changed but not deleted, remove the entry
                  pgmoneta_deque_iterator_remove(iter);
               }
               else
               {
                  // file is changed
                  manifest_changed = true;
                  pgmoneta_art_insert(changed, iter->tag, pgmoneta_value_data(iter->value), ValueString);
                  // changed but not deleted, remove the entry
                  pgmoneta_deque_iterator_remove(iter);
               }
            }
         }
         pgmoneta_deque_iterator_destroy(iter);
         iter = NULL;
         pgmoneta_art_destroy(tree);
         tree = NULL;
      }

      // traverse
      while (!pgmoneta_deque_empty(que))
      {
         char* tag = NULL;
         uintptr_t val = 0;
         manifest_changed = true;
         val = pgmoneta_deque_poll(que, &tag);
         pgmoneta_art_insert(deleted, tag, val, ValueString);
         free(tag);
         free((void*)val);
      }
      // reset right reader for the next left chunk
      if (pgmoneta_csv_reader_reset(r2))
      {
         goto error;
      }
   }
   if (pgmoneta_csv_reader_reset(r1))
   {
      goto error;
   }

   while (pgmoneta_csv_next_row(r2, &cols, &f2))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("Incorrect number of columns in manifest file");
         free(f2);
         goto error;
      }
      if (build_deque(que, r2, f2))
      {
         goto error;
      }
      while (pgmoneta_csv_next_row(r1, &cols, &f1))
      {
         if (cols != MANIFEST_COLUMN_COUNT)
         {
            pgmoneta_log_error("Incorrect number of columns in manifest file");
            free(f1);
            goto error;
         }
         pgmoneta_art_create(&tree);
         if (build_tree(tree, r1, f1))
         {
            goto error;
         }
         pgmoneta_deque_iterator_create(que, &iter);
         while (pgmoneta_deque_iterator_next(iter))
         {
            checksum = (char*)pgmoneta_art_search(tree, iter->tag);
            if (checksum != NULL)
            {
               // the entry is not new, remove it
               pgmoneta_deque_iterator_remove(iter);
            }
         }
         pgmoneta_deque_iterator_destroy(iter);
         iter = NULL;
         pgmoneta_art_destroy(tree);
         tree = NULL;
      }

      while (!pgmoneta_deque_empty(que))
      {
         char* tag = NULL;
         uintptr_t val = 0;
         manifest_changed = true;
         val = pgmoneta_deque_poll(que, &tag);
         pgmoneta_art_insert(added, tag, val, ValueString);
         free(tag);
         free((void*)val);
      }
      if (pgmoneta_csv_reader_reset(r1))
      {
         goto error;
      }
   }

   if (manifest_changed)
   {
      pgmoneta_art_insert(changed, "backup_manifest", (uintptr_t)"backup manifest", ValueString);
   }

   *deleted_files = deleted;
   *changed_files = changed;
   *added_files = added;

   pgmoneta_csv_reader_destroy(r1);
   pgmoneta_csv_reader_destroy(r2);
   pgmoneta_art_destroy(tree);
   pgmoneta_deque_destroy(que);

   return 0;
error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_csv_reader_destroy(r1);
   pgmoneta_csv_reader_destroy(r2);
   pgmoneta_art_destroy(tree);
   pgmoneta_deque_destroy(que);
   pgmoneta_art_destroy(deleted);
   pgmoneta_art_destroy(changed);
   pgmoneta_art_destroy(added);
   return 1;
}

int
pgmoneta_write_postgresql_manifest(struct json* manifest, char* path)
{
   FILE* file = NULL;
   char* checksum = NULL;
   char* escaped_path = NULL;
   int version;
   struct json* files = NULL;
   struct json* f = NULL;
   struct json_iterator* fiter = NULL;
   struct json* wal_ranges = NULL;
   struct json* r = NULL;
   struct json_iterator* riter = NULL;

   if (path == NULL || manifest == NULL)
   {
      goto error;
   }

   if (!pgmoneta_json_contains_key(manifest, MANIFEST_KEY_VERSION))
   {
      pgmoneta_log_error("Manifest doesn't contain necessary version entry");
      goto error;
   }

   version = (int)pgmoneta_json_get(manifest, MANIFEST_KEY_VERSION);

   if ((version >= 2 && !pgmoneta_json_contains_key(manifest, MANIFEST_KEY_SYS_IDENTIFIER)) ||
       !pgmoneta_json_contains_key(manifest, MANIFEST_KEY_FILES) ||
       !pgmoneta_json_contains_key(manifest, MANIFEST_KEY_WAL_RANGES))
   {
      pgmoneta_log_error("Manifest doesn't contain necessary entries");
      goto error;
   }

   files = (struct json*)pgmoneta_json_get(manifest, MANIFEST_KEY_FILES);
   wal_ranges = (struct json*)pgmoneta_json_get(manifest, MANIFEST_KEY_WAL_RANGES);

   pgmoneta_json_iterator_create(files, &fiter);
   pgmoneta_json_iterator_create(wal_ranges, &riter);

   if (pgmoneta_fopen_secure(path, "wb", &file))
   {
      pgmoneta_log_error("Failed to create json file %s", path);
      goto error;
   }

   fprintf(file, "{ \"%s\": %d,\n", MANIFEST_KEY_VERSION, version);

   if (pgmoneta_json_contains_key(manifest, MANIFEST_KEY_SYS_IDENTIFIER))
   {
      fprintf(file, "\"%s\": %" PRIu64 ",\n", MANIFEST_KEY_SYS_IDENTIFIER,
              (uint64_t)pgmoneta_json_get(manifest, MANIFEST_KEY_SYS_IDENTIFIER));
   }

   fprintf(file, "\"%s\": [\n", MANIFEST_KEY_FILES);
   while (pgmoneta_json_iterator_next(fiter))
   {
      f = (struct json*)pgmoneta_value_data(fiter->value);
      escaped_path = pgmoneta_escape_string((char*)pgmoneta_json_get(f, MANIFEST_FILE_KEY_PATH));
      if (escaped_path == NULL)
      {
         pgmoneta_log_error("Failed to escape PostgreSQL manifest file path");
         goto error;
      }
      fprintf(file, "{ \"Path\": \"%s\", \"Size\": %" PRIu64 ", \"Last-Modified\": \"%s\", \"Checksum-Algorithm\": \"%s\", \"Checksum\": \"%s\" }",
              escaped_path,
              (uint64_t)pgmoneta_json_get(f, MANIFEST_FILE_KEY_SIZE),
              (char*)pgmoneta_json_get(f, MANIFEST_FILE_KEY_LAST_MODIFIED),
              (char*)pgmoneta_json_get(f, MANIFEST_FILE_KEY_CHECKSUM_ALGORITHM),
              (char*)pgmoneta_json_get(f, MANIFEST_FILE_KEY_CHECKSUM));
      free(escaped_path);
      escaped_path = NULL;
      if (pgmoneta_json_iterator_has_next(fiter))
      {
         fprintf(file, ",\n");
      }
      else
      {
         fprintf(file, "\n");
      }
   }
   fprintf(file, "],\n");

   fprintf(file, "\"%s\": [\n", MANIFEST_KEY_WAL_RANGES);
   while (pgmoneta_json_iterator_next(riter))
   {
      r = (struct json*)pgmoneta_value_data(riter->value);
      fprintf(file, "{ \"Timeline\": %d, \"Start-LSN\": \"%s\", \"End-LSN\": \"%s\" }",
              (int)pgmoneta_json_get(r, "Timeline"),
              (char*)pgmoneta_json_get(r, "Start-LSN"),
              (char*)pgmoneta_json_get(r, "End-LSN"));
      if (pgmoneta_json_iterator_has_next(riter))
      {
         fprintf(file, ",\n");
      }
      else
      {
         fprintf(file, "\n");
      }
   }
   fprintf(file, "],\n");

   if (fflush(file) != 0 || ferror(file))
   {
      pgmoneta_log_error("Failed to flush PostgreSQL manifest %s: %s", path, strerror(errno));
      goto error;
   }

   if (pgmoneta_create_sha256_file(path, &checksum))
   {
      pgmoneta_log_error("unable to get manifest checksum at %s", path);
      goto error;
   }
   if (fprintf(file, "\"%s\": \"%s\"}\n", MANIFEST_KEY_CHECKSUM, checksum) < 0)
   {
      pgmoneta_log_error("Failed to write PostgreSQL manifest checksum to %s: %s", path, strerror(errno));
      goto error;
   }

   int close_result = fclose(file);
   file = NULL;
   if (close_result != 0)
   {
      pgmoneta_log_error("Failed to close PostgreSQL manifest %s: %s", path, strerror(errno));
      goto error;
   }

   free(checksum);
   pgmoneta_json_iterator_destroy(fiter);
   pgmoneta_json_iterator_destroy(riter);
   return 0;

error:
   free(escaped_path);
   free(checksum);
   pgmoneta_json_iterator_destroy(fiter);
   pgmoneta_json_iterator_destroy(riter);
   if (file != NULL)
   {
      fclose(file);
   }
   return 1;
}

int
pgmoneta_generate_manifest(int version, uint64_t system_id, char* backup_data, struct backup* bck, struct json** m, int server, struct art* nodes)
{
   struct json* manifest = NULL;
   struct json* wal_ranges = NULL;
   struct json* files = NULL;
   struct json* range = NULL;
   char* start_lsn = NULL;
   char* end_lsn = NULL;

   pgmoneta_json_create(&manifest);
   /* put manifest version */
   pgmoneta_json_put(manifest, MANIFEST_KEY_VERSION, (uintptr_t)version, ValueInt32);

   /* put system identifier */
   if (version >= 2)
   {
      pgmoneta_json_put(manifest, MANIFEST_KEY_SYS_IDENTIFIER, (uintptr_t)system_id, ValueInt64);
   }

   /* put files */
   pgmoneta_json_create(&files);
   if (pgmoneta_generate_files_manifest(backup_data, files, server, nodes))
   {
      pgmoneta_json_destroy(files);
      pgmoneta_log_error("Unable to generate manifest records for: %s", backup_data);
      goto error;
   }
   pgmoneta_json_put(manifest, "Files", (uintptr_t)files, ValueJSON);

   /* put wal ranges */
   pgmoneta_json_create(&wal_ranges);
   pgmoneta_json_create(&range);
   start_lsn = pgmoneta_lsn_to_string(pgmoneta_get_lsn(bck->start_lsn_hi32, bck->start_lsn_lo32));
   end_lsn = pgmoneta_lsn_to_string(pgmoneta_get_lsn(bck->end_lsn_hi32, bck->end_lsn_lo32));

   pgmoneta_json_put(range, "Timeline", (uintptr_t)bck->start_timeline, ValueInt32);
   pgmoneta_json_put(range, "Start-LSN", (uintptr_t)start_lsn, ValueString);
   pgmoneta_json_put(range, "End-LSN", (uintptr_t)end_lsn, ValueString);

   pgmoneta_json_append(wal_ranges, (uintptr_t)range, ValueJSON);
   pgmoneta_json_put(manifest, "WAL-Ranges", (uintptr_t)wal_ranges, ValueJSON);

   *m = manifest;

   free(start_lsn);
   free(end_lsn);
   return 0;
error:
   free(start_lsn);
   free(end_lsn);
   pgmoneta_json_destroy(manifest);
   return 1;
}

int
pgmoneta_get_file_manifest(char* path, char* manifest_path, time_t last_modified, struct json** file)
{
   struct json* f = NULL;
   size_t size = 0;
   time_t t;
   struct tm tm_buf;
   char now[MISC_LENGTH];
   char* checksum = NULL;

   *file = NULL;
   pgmoneta_json_create(&f);

   size = pgmoneta_get_file_size(path);

   t = last_modified;
   if (t == 0)
   {
      time(&t);
   }
   gmtime_r(&t, &tm_buf);
   memset(now, 0, sizeof(now));
   strftime(now, sizeof(now), "%Y-%m-%d %H:%M:%S GMT", &tm_buf);

   if (pgmoneta_create_sha512_file(path, &checksum))
   {
      goto error;
   }

   pgmoneta_json_put(f, MANIFEST_FILE_KEY_CHECKSUM_ALGORITHM, (uintptr_t)"SHA512", ValueString);
   pgmoneta_json_put(f, MANIFEST_FILE_KEY_PATH, (uintptr_t)manifest_path, ValueString);
   pgmoneta_json_put(f, MANIFEST_FILE_KEY_SIZE, size, ValueUInt64);
   pgmoneta_json_put(f, MANIFEST_FILE_KEY_LAST_MODIFIED, (uintptr_t)now, ValueString);
   pgmoneta_json_put(f, MANIFEST_FILE_KEY_CHECKSUM, (uintptr_t)checksum, ValueString);
   *file = f;

   free(checksum);
   return 0;

error:
   free(checksum);
   pgmoneta_json_destroy(f);
   return 1;
}

static int
file_manifest_task(struct worker_input* wi)
{
   struct json* file = NULL;
   int ret = 0;

   if (pgmoneta_get_file_manifest(wi->from, wi->to, 0, &file))
   {
      pgmoneta_log_error("Manifest failed for file: %s", wi->from);
      pgmoneta_record_failure(wi->common.workers != NULL ? wi->common.workers->outcome : NULL, "Manifest failed: %s", wi->from);
      ret = 1;
      goto done;
   }

   pgmoneta_deque_add(wi->all, wi->from, (uintptr_t)file, ValueJSON);
   file = NULL;

   if (pgmoneta_is_progress_enabled(wi->level))
   {
      pgmoneta_progress_increment(wi->level, 1);
   }

done:
   pgmoneta_json_destroy(file);
   wi->all = NULL;
   free(wi);

   return ret;
}

static void
do_file_manifest(struct worker_common* wc)
{
   file_manifest_task((struct worker_input*)wc);
}

static int
dispatch_manifest_tasks(int server, char* source_dir, char* rel_path, struct workers* workers, struct deque* all_deque)
{
   char real_path[MAX_PATH];
   char relative_path[MAX_PATH];
   struct stat s;
   struct dirent* dent;
   DIR* dir = NULL;

   dir = opendir(source_dir);
   if (!dir)
   {
      pgmoneta_log_error("Could not open directory: %s", source_dir);
      goto error;
   }

   while ((dent = readdir(dir)) != NULL)
   {
      char* entry_name = dent->d_name;

      if (pgmoneta_compare_string(entry_name, ".") || pgmoneta_compare_string(entry_name, "..") || pgmoneta_compare_string(entry_name, "pg_wal"))
      {
         continue;
      }

      memset(real_path, 0, sizeof(real_path));
      memset(relative_path, 0, sizeof(relative_path));
      pgmoneta_snprintf(real_path, sizeof(real_path), "%s/%s", source_dir, entry_name);
      if (pgmoneta_compare_string(rel_path, ""))
      {
         pgmoneta_snprintf(relative_path, sizeof(relative_path), "%s", entry_name);
      }
      else
      {
         pgmoneta_snprintf(relative_path, sizeof(relative_path), "%s/%s", rel_path, entry_name);
      }

      lstat(real_path, &s);
      if (S_ISDIR(s.st_mode))
      {
         if (dispatch_manifest_tasks(server, real_path, relative_path, workers, all_deque))
         {
            goto error;
         }
      }
      else if (S_ISLNK(s.st_mode))
      {
         char* link_target = NULL;

         if (!pgmoneta_starts_with(relative_path, "pg_tblspc"))
         {
            continue;
         }

         /* manifest for tablespace */
         link_target = pgmoneta_get_symlink(real_path);

         if (link_target == NULL)
         {
            continue;
         }

         if (dispatch_manifest_tasks(server, link_target, relative_path, workers, all_deque))
         {
            free(link_target);
            goto error;
         }

         free(link_target);
      }
      else
      {
         struct worker_input* payload = NULL;

         if (pgmoneta_create_worker_input(NULL, real_path, relative_path, server, workers, &payload))
         {
            goto error;
         }

         payload->all = all_deque;

         if (workers != NULL)
         {
            if (pgmoneta_workers_outcome_ok(workers))
            {
               if (pgmoneta_workers_add(workers, do_file_manifest, (struct worker_common*)payload))
               {
                  free(payload);
                  goto error;
               }
            }
            else
            {
               free(payload);
            }
         }
         else
         {
            if (file_manifest_task(payload))
            {
               goto error;
            }
         }
      }
   }

   closedir(dir);
   return 0;

error:

   if (dir != NULL)
   {
      closedir(dir);
   }

   return 1;
}

int
pgmoneta_generate_files_manifest(char* source_dir, struct json* files, int server, struct art* nodes)
{
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct deque* all_deque = NULL;
   struct deque_iterator* iter = NULL;

   number_of_workers = pgmoneta_get_number_of_workers(server);
   if (number_of_workers > 0)
   {
      if (pgmoneta_workers_initialize(number_of_workers, &workers))
      {
         pgmoneta_log_warn("Manifest: failed to initialize %d workers, running sequentially", number_of_workers);
         workers = NULL;
      }
   }

   if (pgmoneta_deque_create(true, &all_deque))
   {
      goto error;
   }

   if (pgmoneta_is_progress_enabled(server))
   {
      int file_count = pgmoneta_count_files(source_dir);
      pgmoneta_progress_set_total(server, file_count);
   }

   if (dispatch_manifest_tasks(server, source_dir, "", workers, all_deque))
   {
      goto error;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_transfer_failures(workers, nodes);
      goto error;
   }
   pgmoneta_workers_destroy(workers);
   workers = NULL;

   if (pgmoneta_deque_iterator_create(all_deque, &iter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      struct json* file = (struct json*)pgmoneta_value_data(iter->value);
      pgmoneta_json_append(files, (uintptr_t)file, ValueJSON);
      iter->value->data = 0;
   }

   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;

   pgmoneta_deque_destroy(all_deque);
   all_deque = NULL;

   return 0;

error:

   if (workers != NULL)
   {
      pgmoneta_workers_destroy(workers);
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(all_deque);

   return 1;
}

static int
build_deque(struct deque* deque, struct csv_reader* reader, char** f)
{
   char** entry = NULL;
   char* path = NULL;
   char* checksum = NULL;
   int cols = 0;
   if (deque == NULL || f == NULL)
   {
      free(f);
      return 1;
   }
   path = f[MANIFEST_PATH_INDEX];
   checksum = f[MANIFEST_CHECKSUM_INDEX];
   pgmoneta_deque_add(deque, path, (uintptr_t)checksum, ValueString);
   free(f);
   while (deque->size < MANIFEST_CHUNK_SIZE && pgmoneta_csv_next_row(reader, &cols, &entry))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("Incorrect number of columns in manifest file");
         free(entry);
         return 1;
      }
      path = entry[MANIFEST_PATH_INDEX];
      checksum = entry[MANIFEST_CHECKSUM_INDEX];
      pgmoneta_deque_add(deque, path, (uintptr_t)checksum, ValueString);
      free(entry);
      entry = NULL;
   }
   return 0;
}

static int
build_tree(struct art* tree, struct csv_reader* reader, char** f)
{
   char** entry = NULL;
   char* path = NULL;
   int cols = 0;
   if (tree == NULL || f == NULL)
   {
      free(f);
      return 1;
   }
   path = f[MANIFEST_PATH_INDEX];
   pgmoneta_art_insert(tree, path, (uintptr_t)f[MANIFEST_CHECKSUM_INDEX], ValueString);
   free(f);
   while (tree->size < MANIFEST_CHUNK_SIZE && pgmoneta_csv_next_row(reader, &cols, &entry))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("Incorrect number of columns in manifest file");
         free(entry);
         return 1;
      }
      path = entry[MANIFEST_PATH_INDEX];
      pgmoneta_art_insert(tree, path, (uintptr_t)entry[MANIFEST_CHECKSUM_INDEX], ValueString);
      free(entry);
   }
   return 0;
}

int
pgmoneta_manifest_get_paths(char* manifest_path, struct deque** paths)
{
   int cols = 0;
   char** entry = NULL;
   struct csv_reader* reader = NULL;
   struct deque* deque = NULL;

   *paths = NULL;

   if (pgmoneta_deque_create(false, &deque))
   {
      goto error;
   }

   if (pgmoneta_csv_reader_init(manifest_path, &reader))
   {
      goto error;
   }

   while (pgmoneta_csv_next_row(reader, &cols, &entry))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("pgmoneta_manifest_get_paths: incorrect number of columns");
         free(entry);
         goto error;
      }

      /* directory rows carry a trailing slash and are not files */
      if (!pgmoneta_ends_with(entry[MANIFEST_PATH_INDEX], "/"))
      {
         pgmoneta_deque_add(deque, entry[MANIFEST_PATH_INDEX], (uintptr_t)entry[MANIFEST_CHECKSUM_INDEX], ValueString);
      }
      free(entry);
      entry = NULL;
   }

   pgmoneta_csv_reader_destroy(reader);

   *paths = deque;

   return 0;

error:

   pgmoneta_csv_reader_destroy(reader);
   pgmoneta_deque_destroy(deque);

   return 1;
}

int
pgmoneta_manifest_get_directories(char* manifest_path, struct deque** dirs)
{
   int cols = 0;
   char** entry = NULL;
   char* path = NULL;
   size_t len = 0;
   struct csv_reader* reader = NULL;
   struct deque* deque = NULL;

   *dirs = NULL;

   if (pgmoneta_deque_create(false, &deque))
   {
      goto error;
   }

   if (pgmoneta_csv_reader_init(manifest_path, &reader))
   {
      goto error;
   }

   while (pgmoneta_csv_next_row(reader, &cols, &entry))
   {
      if (cols != MANIFEST_COLUMN_COUNT)
      {
         pgmoneta_log_error("pgmoneta_manifest_get_directories: incorrect number of columns");
         free(entry);
         goto error;
      }

      path = entry[MANIFEST_PATH_INDEX];
      len = strlen(path);

      if (len > 1 && path[len - 1] == '/')
      {
         path[len - 1] = '\0';
         pgmoneta_deque_add(deque, path, 0, ValueString);
      }

      free(entry);
      entry = NULL;
   }

   pgmoneta_csv_reader_destroy(reader);

   *dirs = deque;

   return 0;

error:

   pgmoneta_csv_reader_destroy(reader);
   pgmoneta_deque_destroy(deque);

   return 1;
}

int
pgmoneta_manifest_write_directory_entries(struct csv_writer* writer, char* base, char* relative)
{
   DIR* dir = NULL;
   struct dirent* entry = NULL;
   char path[MAX_PATH];
   char child[MAX_PATH];
   char row[MAX_PATH];
   char probe[MAX_PATH];
   struct stat sb;
   bool is_dir = false;
   char* info[MANIFEST_COLUMN_COUNT];

   if (pgmoneta_snprintf(path, sizeof(path), "%s%s%s", base,
                         strlen(relative) > 0 ? "/" : "", relative) <= 0)
   {
      return 1;
   }

   if (!(dir = opendir(path)))
   {
      return 1;
   }

   while ((entry = readdir(dir)) != NULL)
   {
      is_dir = (entry->d_type == DT_DIR);

      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      /* some filesystems do not populate d_type */
      if (entry->d_type == DT_UNKNOWN &&
          pgmoneta_snprintf(probe, sizeof(probe), "%s/%s", path, entry->d_name) > 0 &&
          stat(probe, &sb) == 0)
      {
         is_dir = S_ISDIR(sb.st_mode);
      }

      if (!is_dir)
      {
         continue;
      }

      if (pgmoneta_snprintf(child, sizeof(child), "%s%s%s",
                            relative, strlen(relative) > 0 ? "/" : "", entry->d_name) <= 0 ||
          pgmoneta_snprintf(row, sizeof(row), "%s/", child) <= 0)
      {
         closedir(dir);
         return 1;
      }

      info[MANIFEST_PATH_INDEX] = row;
      info[MANIFEST_CHECKSUM_INDEX] = "-";
      pgmoneta_csv_write(writer, MANIFEST_COLUMN_COUNT, info);

      if (pgmoneta_manifest_write_directory_entries(writer, base, child))
      {
         closedir(dir);
         return 1;
      }
   }

   closedir(dir);

   return 0;
}

int
pgmoneta_manifest_build_wal_ranges(char* lsn_start, char* lsn_stop, uint32_t start_tli, uint32_t stop_tli, char* history_path, struct json** wal_ranges)
{
   struct json* ranges = NULL;
   struct json* range = NULL;
   char* cur_lsn = NULL;
   struct deque* switch_points = NULL;
   struct timeline_history* entry = NULL;
   struct deque_iterator* iter = NULL;

   if (wal_ranges == NULL)
   {
      return 1;
   }
   *wal_ranges = NULL;
   if (lsn_start == NULL || lsn_stop == NULL || start_tli == 0 || start_tli > stop_tli)
   {
      return 1;
   }
   if (pgmoneta_json_create(&ranges))
   {
      goto error;
   }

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
         if (pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON))
         {
            goto error;
         }
         range = NULL;
         cur_lsn = entry->lsn;
      }
      if (wal_range_create(stop_tli, cur_lsn, lsn_stop, &range))
      {
         pgmoneta_log_error("Failed to create WAL range");
         goto error;
      }
      if (pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON))
      {
         goto error;
      }
      range = NULL;
   }
   else
   {
      if (wal_range_create(start_tli, lsn_start, lsn_stop, &range))
      {
         pgmoneta_log_error("Failed to create WAL range");
         goto error;
      }
      if (pgmoneta_json_append(ranges, (uintptr_t)range, ValueJSON))
      {
         goto error;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(switch_points);
   *wal_ranges = ranges;
   return 0;
error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(switch_points);
   pgmoneta_json_destroy(range);
   pgmoneta_json_destroy(ranges);
   return 1;
}

static int
read_history(char* history_path, struct deque** switch_points)
{
   struct deque* sp = NULL;
   FILE* file = NULL;
   char line[1024];
   char* ptr = NULL;
   uint32_t timeline;
   uint32_t high;
   uint32_t low;
   struct timeline_history* entry = NULL;

   *switch_points = NULL;
   if (pgmoneta_deque_create(false, &sp))
   {
      goto error;
   }
   if (pgmoneta_fopen_secure(history_path, "r", &file))
   {
      pgmoneta_log_error("Failed to read history file %s", history_path);
      goto error;
   }

   while (fgets(line, sizeof(line), file) != NULL)
   {
      ptr = line;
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
      if (pgmoneta_deque_add(sp, NULL, (uintptr_t)entry, ValueMem))
      {
         free(entry);
         goto error;
      }
   }

   if (ferror(file))
   {
      goto error;
   }
   fclose(file);
   *switch_points = sp;
   return 0;
error:
   if (file != NULL)
   {
      fclose(file);
   }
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

int
pgmoneta_manifest_add_file(struct json* files, struct json* file, struct csv_writer* writer, bool reference)
{
   char* columns[MANIFEST_COLUMN_COUNT];

   columns[MANIFEST_PATH_INDEX] = (char*)pgmoneta_json_get(file, MANIFEST_FILE_KEY_PATH);
   columns[MANIFEST_CHECKSUM_INDEX] = (char*)pgmoneta_json_get(file, MANIFEST_FILE_KEY_CHECKSUM);
   if (pgmoneta_csv_write(writer, MANIFEST_COLUMN_COUNT, columns))
   {
      pgmoneta_log_error("Failed to write imported file manifest row");
      goto error;
   }
   if (pgmoneta_json_append(files, (uintptr_t)file, reference ? ValueJSONRef : ValueJSON))
   {
      pgmoneta_log_error("Failed to append imported file to PostgreSQL manifest");
      goto error;
   }
   return 0;
error:
   return 1;
}
