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
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NAME             "walinfo"
#define WALINFO_SEGMENTS 16
#define WALINFO_RECORDS  2000
#define WALINFO_BYTES    (8 * 1024 * 1024)

struct walinfo_scan
{
   struct json* records;
   size_t bytes;
   int count;
   bool truncated;
};

static int
scan_segment(int srv, char* directory, char* name, struct walinfo_scan* scan)
{
   int result = 1;
   char temporary[MAX_PATH];
   char* source = NULL;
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

   source = pgmoneta_format_and_append(NULL, "%s/%s", directory, name);
   extracted = pgmoneta_format_and_append(NULL, "%s/%s", temporary, name);
   if (source == NULL || extracted == NULL ||
       pgmoneta_extract_file(source, PGMONETA_FILE_TYPE_UNKNOWN, true, NULL, &extracted) ||
       pgmoneta_read_walfile(srv, extracted, &wal) ||
       pgmoneta_deque_iterator_create_reverse(wal->records, &iter))
   {
      goto done;
   }

   while (pgmoneta_deque_iterator_prev(iter))
   {
      struct decoded_xlog_record* entry = (struct decoded_xlog_record*)pgmoneta_value_data(iter->value);
      if (scan->count == WALINFO_RECORDS)
      {
         scan->truncated = true;
         break;
      }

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
      if (bytes > WALINFO_BYTES - scan->bytes)
      {
         scan->truncated = true;
         break;
      }
      if (pgmoneta_json_append(scan->records, (uintptr_t)wrapper, ValueJSON))
      {
         goto done;
      }
      wrapper = NULL;
      scan->bytes += bytes;
      scan->count++;
   }
   result = 0;

done:
   free(serialized);
   pgmoneta_json_destroy(record);
   pgmoneta_json_destroy(wrapper);
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_destroy_walfile(wal);
   free(source);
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
   char* file = NULL;
   char* directory = pgmoneta_get_server_wal(srv);
   struct deque* files = NULL;
   struct stat status;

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
      if (!pgmoneta_ends_with(file, ".partial") && strncmp(previous, file, 24) != 0)
      {
         if (segments == WALINFO_SEGMENTS || scan->count == WALINFO_RECORDS ||
             (segments > 0 && strncmp(timeline, file, 8) != 0))
         {
            scan->truncated = true;
            break;
         }
         memcpy(timeline, file, 8);
         memcpy(previous, file, 24);
         segments++;
         if (scan_segment(srv, directory, file, scan))
         {
            goto done;
         }
         if (scan->truncated)
         {
            break;
         }
      }
      free(file);
      file = NULL;
   }
   result = 0;

done:
   free(file);
   free(directory);
   pgmoneta_deque_destroy(files);
   return result;
}

void
pgmoneta_walinfo_request(int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
{
   int srv = -1;
   int error = MANAGEMENT_ERROR_WALINFO_READ;
   char* server = NULL;
   struct json* response = NULL;
   struct walinfo_scan scan = {0};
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

   if (pgmoneta_json_create(&scan.records) ||
       pgmoneta_deque_create(false, (struct deque**)&scan.records->elements))
   {
      goto done;
   }
   scan.records->type = JSONArray;
   if (scan_archive(srv, &scan) ||
       pgmoneta_management_create_response(payload, srv, &response) ||
       pgmoneta_json_put(response, "Truncated", scan.truncated, ValueBool) ||
       pgmoneta_json_put(response, "WAL", (uintptr_t)scan.records, ValueJSON))
   {
      goto done;
   }
   scan.records = NULL;

   clock_gettime(CLOCK_MONOTONIC, &end);
   error = pgmoneta_management_response_ok(NULL, client_fd, start, end, compression, encryption, payload)
              ? MANAGEMENT_ERROR_WALINFO_NETWORK
              : 0;

done:
   if (error != 0)
   {
      pgmoneta_management_response_error(NULL, client_fd, server, error, NAME, compression, encryption, payload);
   }
   pgmoneta_json_destroy(scan.records);
   pgmoneta_json_destroy(payload);
   pgmoneta_disconnect(client_fd);
   pgmoneta_stop_logging();
   exit(error != 0);
}
