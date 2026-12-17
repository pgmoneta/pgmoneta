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
#include <deque.h>
#include <extraction.h>
#include <json.h>
#include <logging.h>
#include <management.h>
#include <network.h>
#include <utils.h>
#include <wal.h>
#include <walfile.h>
#include <walfile/wal_reader.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NAME             "walinfo"
#define WALINFO_SEGMENTS 16
#define WALINFO_RECORDS  2000
#define WALINFO_BYTES    (8 * 1024 * 1024)

struct walinfo_entry
{
   struct json* wrapper;
   size_t bytes;
};

struct walinfo_scan
{
   struct walinfo_entry* entries;
   size_t head;
   size_t count;
   size_t bytes;
   bool truncated;
};

static void
cleanup_partial_record(void)
{
   if (partial_record == NULL)
   {
      return;
   }
   free(partial_record->xlog_record);
   free(partial_record->data_buffer);
   free(partial_record);
   partial_record = NULL;
}

static void
walinfo_scan_evict_oldest(struct walinfo_scan* scan)
{
   pgmoneta_json_destroy(scan->entries[scan->head].wrapper);
   scan->entries[scan->head].wrapper = NULL;
   scan->bytes -= scan->entries[scan->head].bytes;
   scan->entries[scan->head].bytes = 0;
   scan->head = (scan->head + 1) % WALINFO_RECORDS;
   scan->count--;
}

static void
walinfo_scan_clear(struct walinfo_scan* scan)
{
   while (scan->count > 0)
   {
      walinfo_scan_evict_oldest(scan);
   }
}

static void
walinfo_scan_push(struct walinfo_scan* scan, struct json* wrapper, size_t bytes)
{
   if (bytes > WALINFO_BYTES)
   {
      walinfo_scan_clear(scan);
      pgmoneta_json_destroy(wrapper);
      scan->truncated = true;
      return;
   }

   while (scan->count == WALINFO_RECORDS || bytes > WALINFO_BYTES - scan->bytes)
   {
      walinfo_scan_evict_oldest(scan);
      scan->truncated = true;
   }

   size_t tail = (scan->head + scan->count) % WALINFO_RECORDS;
   scan->entries[tail].wrapper = wrapper;
   scan->entries[tail].bytes = bytes;
   scan->bytes += bytes;
   scan->count++;
}

static int
walinfo_scan_to_json(struct walinfo_scan* scan, struct json** out)
{
   struct json* records = NULL;

   if (pgmoneta_json_create(&records) ||
       pgmoneta_deque_create(false, (struct deque**)&records->elements))
   {
      pgmoneta_json_destroy(records);
      return 1;
   }
   records->type = JSONArray;

   while (scan->count > 0)
   {
      size_t idx = (scan->head + scan->count - 1) % WALINFO_RECORDS;
      struct json* wrapper = scan->entries[idx].wrapper;
      if (pgmoneta_json_append(records, (uintptr_t)wrapper, ValueJSON))
      {
         pgmoneta_json_destroy(records);
         return 1;
      }
      scan->entries[idx].wrapper = NULL;
      scan->bytes -= scan->entries[idx].bytes;
      scan->entries[idx].bytes = 0;
      scan->count--;
   }

   *out = records;
   return 0;
}

static char*
find_segment(char* directory, char* name)
{
   struct deque* files = NULL;
   char* file = NULL;

   if (pgmoneta_get_wal_files(directory, &files))
   {
      return NULL;
   }

   while ((file = (char*)pgmoneta_deque_poll(files, NULL)) != NULL)
   {
      if (strncmp(file, name, 24) == 0 && !pgmoneta_ends_with(file, ".partial"))
      {
         break;
      }
      free(file);
   }

   pgmoneta_deque_destroy(files);
   return file;
}

static int
stage_segment(FILE* source, char* path)
{
   FILE* destination = NULL;
   char buffer[8192];
   size_t bytes;
   int result = 0;

   if (pgmoneta_fopen_secure(path, "wb", &destination))
   {
      return 1;
   }
   while ((bytes = fread(buffer, 1, sizeof(buffer), source)) > 0)
   {
      if (fwrite(buffer, 1, bytes, destination) != bytes)
      {
         result = 1;
         break;
      }
   }
   if (ferror(source))
   {
      result = 1;
   }
   if (fclose(destination) != 0)
   {
      result = 1;
   }
   return result;
}

static int
extract_segment(char* directory, char* name, char* temporary, char** extracted)
{
   char* replacement = NULL;
   int result = 1;

   /* The archive worker can compress and then encrypt the listed segment. */
   for (int attempt = 0; attempt < 3; attempt++)
   {
      char* current = replacement != NULL ? replacement : name;
      char* source = pgmoneta_format_and_append(NULL, "%s/%s", directory, current);
      char* staged = NULL;
      char* destination = NULL;
      FILE* input = NULL;
      bool moved;

      if (source == NULL)
      {
         break;
      }
      /* Open once so later archive renames cannot interrupt the read. */
      moved = pgmoneta_fopen_secure(source, "rb", &input) != 0 && errno == ENOENT;
      free(source);

      if (input != NULL)
      {
         /* The decoder and decompressor reopen paths, so give them a stable copy. */
         staged = pgmoneta_format_and_append(NULL, "%s/%s", temporary, current);
         if (staged != NULL && !stage_segment(input, staged))
         {
            if (strlen(current) == 24)
            {
               *extracted = staged;
               staged = NULL;
               result = 0;
            }
            else
            {
               destination = pgmoneta_append(NULL, staged);
               if (destination != NULL &&
                   !pgmoneta_extract_file(staged, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &destination))
               {
                  *extracted = destination;
                  destination = NULL;
                  result = 0;
               }
            }
         }
         fclose(input);
         free(staged);
         free(destination);
         break;
      }

      if (!moved || attempt == 2)
      {
         break;
      }
      free(replacement);
      replacement = find_segment(directory, name);
      if (replacement == NULL)
      {
         break;
      }
   }

   free(replacement);
   return result;
}

static int
scan_segment(int srv, char* directory, char* name, struct walinfo_scan* scan)
{
   int result = 1;
   char temporary[MAX_PATH];
   char* extracted = NULL;
   struct walfile* wal = NULL;
   struct deque_iterator* iter = NULL;
   struct json* record = NULL;
   struct json* wrapper = NULL;
   char* serialized = NULL;

   pgmoneta_snprintf(temporary, sizeof(temporary), "%s/pgmoneta-walinfo-XXXXXX", pgmoneta_get_tmpdir());
   if (mkdtemp(temporary) == NULL)
   {
      return 1;
   }

   if (extract_segment(directory, name, temporary, &extracted) ||
       pgmoneta_read_walfile(srv, extracted, &wal) ||
       pgmoneta_deque_iterator_create(wal->records, &iter))
   {
      goto done;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      struct decoded_xlog_record* entry = (struct decoded_xlog_record*)pgmoneta_value_data(iter->value);

      record = pgmoneta_wal_record_json(entry, wal->magic_number, wal->xid_ts_map);
      if (record == NULL ||
          (!entry->partial && entry->has_xact_timestamp &&
           pgmoneta_json_put(record, "TimestampPgMicros", (uintptr_t)entry->xact_timestamp, ValueInt64)) ||
          pgmoneta_json_create(&wrapper) ||
          pgmoneta_json_put(wrapper, "Record", (uintptr_t)record, ValueJSON))
      {
         goto done;
      }
      record = NULL;

      serialized = pgmoneta_json_to_string(wrapper, FORMAT_JSON_COMPACT, NULL, 0);
      if (serialized == NULL)
      {
         goto done;
      }
      size_t bytes = strlen(serialized) + 1;
      free(serialized);
      serialized = NULL;

      walinfo_scan_push(scan, wrapper, bytes);
      wrapper = NULL;
   }
   result = 0;

done:
   free(serialized);
   pgmoneta_json_destroy(record);
   pgmoneta_json_destroy(wrapper);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_destroy_walfile(wal);
   free(extracted);
   pgmoneta_delete_directory(temporary);
   return result;
}

static int
scan_archive(int srv, struct walinfo_scan* scan)
{
   int result = 1;
   int segments = 0;
   char timeline[9] = {0};
   char previous[25] = {0};
   char* selected[WALINFO_SEGMENTS] = {0};
   char* file = NULL;
   char* directory = pgmoneta_get_server_wal(srv);
   struct deque* files = NULL;
   struct stat status;

   cleanup_partial_record();

   if (directory == NULL)
   {
      goto done;
   }
   if (stat(directory, &status) != 0)
   {
      result = errno == ENOENT ? 0 : 1;
      goto done;
   }
   if (pgmoneta_get_wal_files(directory, &files))
   {
      goto done;
   }

   while ((file = (char*)pgmoneta_deque_poll_last(files, NULL)) != NULL)
   {
      if (pgmoneta_ends_with(file, ".partial"))
      {
         free(file);
         file = NULL;
         continue;
      }
      if (strncmp(previous, file, 24) == 0)
      {
         /* Prefer the source while the worker may still be writing its replacement. */
         free(selected[segments - 1]);
         selected[segments - 1] = file;
      }
      else
      {
         if (segments == WALINFO_SEGMENTS ||
             (segments > 0 && strncmp(timeline, file, 8) != 0))
         {
            scan->truncated = true;
            break;
         }
         memcpy(timeline, file, 8);
         memcpy(previous, file, 24);
         selected[segments++] = file;
      }
      file = NULL;
   }

   for (int i = segments - 1; i >= 0; i--)
   {
      if (scan_segment(srv, directory, selected[i], scan))
      {
         goto done;
      }
   }
   result = 0;

done:
   cleanup_partial_record();
   for (int i = 0; i < segments; i++)
   {
      free(selected[i]);
   }
   free(file);
   free(directory);
   pgmoneta_deque_destroy(files);
   return result;
}

int
pgmoneta_walinfo_scan(int srv, struct json** records, bool* truncated)
{
   int result = 1;
   struct walinfo_scan scan = {0};

   if (records == NULL || truncated == NULL)
   {
      return 1;
   }
   *records = NULL;
   *truncated = false;

   scan.entries = calloc(WALINFO_RECORDS, sizeof(struct walinfo_entry));
   if (scan.entries == NULL)
   {
      goto done;
   }

   if (scan_archive(srv, &scan) || walinfo_scan_to_json(&scan, records))
   {
      goto done;
   }

   *truncated = scan.truncated;
   result = 0;

done:
   walinfo_scan_clear(&scan);
   free(scan.entries);
   return result;
}

void
pgmoneta_walinfo_request(int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
{
   int srv = -1;
   int error = MANAGEMENT_ERROR_WALINFO_READ;
   char* server = NULL;
   struct json* response = NULL;
   struct json* records = NULL;
   bool truncated = false;
   struct timespec start;
   struct timespec end;
   struct main_configuration* config = (struct main_configuration*)shmem;
   enum value_type type;

   pgmoneta_start_logging();
   clock_gettime(CLOCK_MONOTONIC, &start);
   struct json* request = (struct json*)pgmoneta_json_get_typed(payload, MANAGEMENT_CATEGORY_REQUEST, &type);
   if (type == ValueJSON && request != NULL)
   {
      server = (char*)pgmoneta_json_get_typed(request, MANAGEMENT_ARGUMENT_SERVER, &type);
      if (type != ValueString)
      {
         server = NULL;
      }
   }
   for (int i = 0; server != NULL && i < config->common.number_of_servers; i++)
   {
      if (strcmp(config->common.servers[i].name, server) == 0)
      {
         srv = i;
         break;
      }
   }
   if (srv < 0)
   {
      error = MANAGEMENT_ERROR_WALINFO_NOSERVER;
      goto done;
   }

   if (pgmoneta_walinfo_scan(srv, &records, &truncated) ||
       pgmoneta_management_create_response(payload, srv, &response) ||
       pgmoneta_json_put(response, "Truncated", truncated, ValueBool) ||
       pgmoneta_json_put(response, "WAL", (uintptr_t)records, ValueJSON))
   {
      goto done;
   }
   records = NULL;

   clock_gettime(CLOCK_MONOTONIC, &end);
   error = pgmoneta_management_response_ok(NULL, client_fd, start, end, compression, encryption, payload)
              ? MANAGEMENT_ERROR_WALINFO_NETWORK
              : 0;

done:
   if (error != 0)
   {
      pgmoneta_management_response_error(NULL, client_fd, server, error, NAME, compression, encryption, payload);
   }
   pgmoneta_json_destroy(records);
   pgmoneta_json_destroy(payload);
   pgmoneta_disconnect(client_fd);
   pgmoneta_stop_logging();
   exit(error != 0);
}
