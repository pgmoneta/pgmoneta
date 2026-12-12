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
#include <achv.h>
#include <backup.h>
#include <files.h>
#include <job.h>
#include <logging.h>
#include <lz4_compression.h>
#include <management.h>
#include <manifest.h>
#include <network.h>
#include <progress.h>
#include <restore.h>
#include <security.h>
#include <storage.h>
#include <stream.h>
#include <utils.h>
#include <value.h>
#include <vfile.h>
#include <workflow.h>

#include <archive.h>
#include <archive_entry.h>
#include <errno.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NAME "archive"

static char* basebackup_archive_extension(void);

void
pgmoneta_archive(SSL* ssl, int client_fd, int server, uint8_t compression, uint8_t encryption, struct json* payload)
{
   bool active = false;
   bool locked = false;
   bool restored = false;
   char* identifier = NULL;
   char* position = NULL;
   char* directory = NULL;
   char* elapsed = NULL;
   char* real_directory = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   char* label = NULL;
   char* output = NULL;
   char* filename = NULL;
   char* staging = NULL;
   char* en = NULL;
   int ec = -1;
   struct backup* backup = NULL;
   struct workflow* workflow = NULL;
   struct art* nodes = NULL;
   struct json* req = NULL;
   struct json* response = NULL;
   struct json* hdr = NULL;
   struct main_configuration* config;
   enum value_type async_type = ValueBool;
   bool async = false;

   pgmoneta_start_logging();

   config = (struct main_configuration*)shmem;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (!atomic_compare_exchange_strong(&config->common.servers[server].repository, &active, true))
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_ACTIVE;
      pgmoneta_log_info("Archive: Server %s is active", config->common.servers[server].name);
      pgmoneta_log_debug("Backup=%s, Restore=%s, Archive=%s, Delete=%s, Retention=%s",
                         config->common.servers[server].active_backup ? "Yes" : "No",
                         config->common.servers[server].active_restore ? "Yes" : "No",
                         config->common.servers[server].active_archive ? "Yes" : "No",
                         config->common.servers[server].active_delete ? "Yes" : "No",
                         config->common.servers[server].active_retention ? "Yes" : "No");
      goto error;
   }

   locked = true;
   config->common.servers[server].repository_pid = getpid();
   config->common.servers[server].active_archive = true;

   req = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   hdr = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_HEADER);
   identifier = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_BACKUP);
   position = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_POSITION);
   directory = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_DIRECTORY);

   if (pgmoneta_art_create(&nodes))
   {
      goto error;
   }

   if (pgmoneta_art_insert(nodes, USER_POSITION, (uintptr_t)position, ValueString))
   {
      goto error;
   }

   if (pgmoneta_art_insert(nodes, NODE_TARGET_ROOT, (uintptr_t)directory, ValueString))
   {
      goto error;
   }

   if (pgmoneta_art_insert(nodes, USER_DIRECTORY, (uintptr_t)directory, ValueString))
   {
      goto error;
   }

   if (pgmoneta_workflow_nodes(server, identifier, nodes, &backup))
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_NOBACKUP;
      pgmoneta_log_warn("Archive: No identifier for %s/%s", config->common.servers[server].name, identifier);
      goto error;
   }

   if (backup == NULL)
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_NOBACKUP;
      pgmoneta_log_warn("Archive: No identifier for %s/%s", config->common.servers[server].name, identifier);
      goto error;
   }

   label = pgmoneta_append(label, backup->label);

   real_directory = pgmoneta_append(real_directory, directory);
   if (!pgmoneta_ends_with(real_directory, "/"))
   {
      real_directory = pgmoneta_append_char(real_directory, '/');
   }
   real_directory = pgmoneta_append(real_directory, config->common.servers[server].name);
   real_directory = pgmoneta_append_char(real_directory, '-');
   real_directory = pgmoneta_append(real_directory, backup->label);

   if (pgmoneta_exists(real_directory))
   {
      pgmoneta_delete_directory(real_directory);
   }

   pgmoneta_mkdir(real_directory);

   if (pgmoneta_art_insert(nodes, NODE_TARGET_BASE, (uintptr_t)real_directory, ValueString))
   {
      goto error;
   }

   async = (bool)pgmoneta_json_get_typed(hdr, MANAGEMENT_ARGUMENT_ASYNC, &async_type);
   if (async)
   {
      int error = 0;
      struct json* async_response = NULL;
      struct json* async_payload = NULL;
      struct timespec job_start_t;

      if (pgmoneta_job_init(server, WORKFLOW_TYPE_ARCHIVE))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      if (pgmoneta_json_clone(payload, &async_payload) ||
          pgmoneta_management_create_response(async_payload, server, &async_response))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      if (pgmoneta_job_add_async_data(server, async_response))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

#ifdef HAVE_FREEBSD
      clock_gettime(CLOCK_MONOTONIC_FAST, &job_start_t);
#else
      clock_gettime(CLOCK_MONOTONIC_RAW, &job_start_t);
#endif

      if (pgmoneta_management_response_ok(NULL, client_fd, start_t, job_start_t, compression, encryption, async_payload))
      {
         error = MANAGEMENT_ERROR_ARCHIVE_NETWORK;
         pgmoneta_log_error("Archive: Error sending async response for %s/%s", config->common.servers[server].name, identifier);
         goto job_error;
      }

      pgmoneta_json_destroy(async_payload);
      pgmoneta_disconnect(client_fd);
      pgmoneta_job_update_state(server, JOB_STATE_RUNNING);

job_error:
      if (error != 0)
      {
         async = false;
         pgmoneta_job_cleanup(server);
         pgmoneta_json_destroy(async_payload);
         ec = error;
         goto error;
      }
   }
   if (pgmoneta_storage_remote_stage_backup(server, backup, nodes, &staging))
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_RESTORE;
      goto error;
   }

   if (pgmoneta_restore_backup(nodes))
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_RESTORE;
      goto error;
   }
   restored = true;

   if (staging != NULL)
   {
      char* orig_server_backup = pgmoneta_get_server_backup(server);
      char* orig_backup_base = pgmoneta_get_server_backup_identifier(server, backup->label);
      char* orig_backup_data = pgmoneta_get_server_backup_identifier_data(server, backup->label);

      pgmoneta_storage_remote_unstage(nodes, &staging);

      if (orig_server_backup == NULL || orig_backup_base == NULL || orig_backup_data == NULL ||
          pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)orig_server_backup, ValueString) ||
          pgmoneta_art_insert(nodes, NODE_BACKUP_BASE, (uintptr_t)orig_backup_base, ValueString) ||
          pgmoneta_art_insert(nodes, NODE_BACKUP_DATA, (uintptr_t)orig_backup_data, ValueString) ||
          pgmoneta_art_insert(nodes, NODE_STAGED, false, ValueBool))
      {
         free(orig_server_backup);
         free(orig_backup_base);
         free(orig_backup_data);
         ec = MANAGEMENT_ERROR_ARCHIVE_RESTORE;
         goto error;
      }

      free(orig_server_backup);
      free(orig_backup_base);
      free(orig_backup_data);
   }

   workflow = pgmoneta_workflow_create(WORKFLOW_TYPE_ARCHIVE, backup);

   if (pgmoneta_workflow_execute(workflow, nodes, &en, &ec))
   {
      goto error;
   }

   if (pgmoneta_management_create_response(payload, server, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      goto error;
   }

   filename = pgmoneta_append(filename, (char*)pgmoneta_art_search(nodes, NODE_TARGET_FILE));
   {
      char* suffix = NULL;
      if (pgmoneta_extraction_get_suffix(config->compression_type, config->common.encryption, &suffix))
      {
         goto error;
      }
      if (suffix != NULL)
      {
         filename = pgmoneta_append(filename, suffix);
         free(suffix);
      }
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[server].name, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)label, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_FILENAME, (uintptr_t)filename, ValueString);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (async)
   {
      struct json* outcome = NULL;
      pgmoneta_job_update_state(server, JOB_STATE_COMPLETED);
      pgmoneta_job_update_phase(server, PHASE_NONE);
      if (pgmoneta_management_create_outcome_success(payload, start_t, end_t, &outcome) ||
          pgmoneta_job_finish(server, payload))
      {
         ec = MANAGEMENT_ERROR_ARCHIVE_ERROR;
         goto error;
      }
   }
   else if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_ARCHIVE_NETWORK;
      pgmoneta_log_error("Archive: Error sending response for %s/%s", config->common.servers[server].name, identifier);
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("Archive: %s/%s (Elapsed: %s)", config->common.servers[server].name, label, elapsed);

   free(elapsed);

   pgmoneta_art_destroy(nodes);

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   if (locked)
   {
      config->common.servers[server].active_archive = false;
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }

#ifdef DEBUG
   pgmoneta_log_debug("Archive: Released repository lock");
#endif

   pgmoneta_stop_logging();

   free(label);
   free(output);
   free(real_directory);
   free(staging);

   exit(0);

error:

   if (staging != NULL)
   {
      pgmoneta_storage_remote_unstage(nodes, &staging);
   }

   if (pgmoneta_exists(real_directory))
   {
      pgmoneta_delete_directory(real_directory);
   }

   if (restored)
   {
      pgmoneta_delete_restore_tablespaces(server, directory, backup);
   }

   pgmoneta_management_response_error_with_nodes(ssl, client_fd,
                                                 config->common.servers[server].name,
                                                 ec != -1 ? ec : MANAGEMENT_ERROR_ARCHIVE_ERROR, en != NULL ? en : NAME,
                                                 compression, encryption, payload, nodes);

   pgmoneta_art_destroy(nodes);

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   if (locked)
   {
      config->common.servers[server].active_archive = false;
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }

   pgmoneta_stop_logging();

   free(label);
   free(output);
   free(real_directory);

   exit(1);
}

int
pgmoneta_receive_archive_files(int srv, SSL* ssl, int socket, struct stream_buffer* buffer, char* basedir, struct tablespace* tablespaces)
{
   char directory[MAX_PATH];
   char link_path[MAX_PATH];
   char null_buffer[2 * 512]; // 2 tar block size of terminator null bytes
   FILE* file = NULL;
   struct query_response* response = NULL;
   struct message* msg = NULL;
   struct tuple* tup = NULL;
   struct art* file_sizes = NULL;
   struct art* file_checksums = NULL;

   pgmoneta_art_create(&file_sizes);
   pgmoneta_art_create(&file_checksums);

   // Receive the second result set
   if (pgmoneta_consume_data_row_messages(srv, ssl, socket, buffer, &response))
   {
      goto error;
   }
   if (response == NULL)
   {
      pgmoneta_log_error("Backup: No tablespace listing was returned");
      goto error;
   }
   tup = response->tuples;
   while (tup != NULL)
   {
      char file_path[MAX_PATH];
      char directory[MAX_PATH];
      char manifest_prefix[MAX_PATH];
      char* archive_ext = basebackup_archive_extension();
      memset(file_path, 0, sizeof(file_path));
      memset(directory, 0, sizeof(directory));
      memset(manifest_prefix, 0, sizeof(manifest_prefix));
      if (tup->data[1] == NULL)
      {
         // main data directory
         if (pgmoneta_ends_with(basedir, "/"))
         {
            pgmoneta_snprintf(file_path, sizeof(file_path), "%sdata/base%s", basedir, archive_ext);
            pgmoneta_snprintf(directory, sizeof(directory), "%sdata/", basedir);
         }
         else
         {
            pgmoneta_snprintf(file_path, sizeof(file_path), "%s/data/base%s", basedir, archive_ext);
            pgmoneta_snprintf(directory, sizeof(directory), "%s/data/", basedir);
         }
      }
      else
      {
         // user level tablespace
         struct tablespace* tblspc = tablespaces;
         while (tblspc != NULL)
         {
            if (pgmoneta_compare_string(tup->data[1], tblspc->path))
            {
               tblspc->oid = atoi(tup->data[0]);
               break;
            }
            tblspc = tblspc->next;
         }
         pgmoneta_snprintf(manifest_prefix, sizeof(manifest_prefix), "pg_tblspc/%d/", tblspc->oid);
         if (pgmoneta_ends_with(basedir, "/"))
         {
            pgmoneta_snprintf(file_path, sizeof(file_path), "%stblspc_%s/%s%s", basedir, tblspc->name, tblspc->name, archive_ext);
            pgmoneta_snprintf(directory, sizeof(directory), "%stblspc_%s/", basedir, tblspc->name);
         }
         else
         {
            pgmoneta_snprintf(file_path, sizeof(file_path), "%s/tblspc_%s/%s%s", basedir, tblspc->name, tblspc->name, archive_ext);
            pgmoneta_snprintf(directory, sizeof(directory), "%s/tblspc_%s/", basedir, tblspc->name);
         }
      }
      pgmoneta_mkdir(directory);
      if (pgmoneta_fopen_secure(file_path, "wb", &file))
      {
         pgmoneta_log_error("Could not create archive tar file");
         goto error;
      }

      msg = (struct message*)malloc(sizeof(struct message));
      if (msg == NULL)
      {
         pgmoneta_log_error("Failed to allocate memory for msg");
         fclose(file);
         file = NULL;
         goto error;
      }

      memset(msg, 0, sizeof(struct message));

      // get the copy out response
      while (msg != NULL && msg->kind != 'H')
      {
         if (pgmoneta_consume_copy_stream_start(srv, ssl, socket, buffer, msg) != MESSAGE_STATUS_OK)
         {
            fflush(file);
            fclose(file);
            goto error;
         }
         if (msg->kind == 'E' || msg->kind == 'f')
         {
            pgmoneta_log_copyfail_message(msg);
            pgmoneta_log_error_response_message(msg);
            fflush(file);
            fclose(file);
            goto error;
         }
         pgmoneta_consume_copy_stream_end(buffer, msg);
      }
      while (msg->kind != 'c')
      {
         if (pgmoneta_consume_copy_stream_start(srv, ssl, socket, buffer, msg) != MESSAGE_STATUS_OK)
         {
            fflush(file);
            fclose(file);
            goto error;
         }
         if (msg->kind == 'E' || msg->kind == 'f')
         {
            pgmoneta_log_copyfail_message(msg);
            pgmoneta_log_error_response_message(msg);
            fflush(file);
            fclose(file);
            goto error;
         }

         if (msg->kind == 'd' && msg->length > 0)
         {
            // copy data
            if (fwrite(msg->data, msg->length, 1, file) != 1)
            {
               pgmoneta_log_error("could not write to file %s", file_path);
               fflush(file);
               fclose(file);
               goto error;
            }
         }
         pgmoneta_consume_copy_stream_end(buffer, msg);
      }
      //append two blocks of null bytes to the end of the tar file
      memset(null_buffer, 0, 2 * 512);
      if (fwrite(null_buffer, 2 * 512, 1, file) != 1)
      {
         pgmoneta_log_error("could not write to file %s", file_path);
         fflush(file);
         fclose(file);
         goto error;
      }
      /* fclose() writes the last buffer, so a full disk can show up only here */
      if (fclose(file) != 0)
      {
         pgmoneta_log_error("could not write to file %s: %s", file_path, strerror(errno));
         file = NULL;
         goto error;
      }
      file = NULL;

      // extract the file
      if (pgmoneta_extract_backup_tar_file(file_path, directory, manifest_prefix, file_checksums, file_sizes))
      {
         goto error;
      }
      remove(file_path);
      pgmoneta_free_message(msg);

      msg = NULL;
      tup = tup->next;
   }

   if (pgmoneta_receive_manifest_file(srv, ssl, socket, buffer, basedir))
   {
      goto error;
   }

   // update symbolic link
   struct tablespace* tblspc = tablespaces;
   while (tblspc != NULL)
   {
      memset(link_path, 0, sizeof(link_path));
      memset(directory, 0, sizeof(directory));

      if (pgmoneta_ends_with(basedir, "/"))
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%sdata/pg_tblspc/%d", basedir, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%stblspc_%s/", basedir, tblspc->name);
      }
      else
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%s/data/pg_tblspc/%d", basedir, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%s/tblspc_%s/", basedir, tblspc->name);
      }

      unlink(link_path);
      pgmoneta_symlink_file(link_path, directory);
      tblspc = tblspc->next;
   }

   memset(directory, 0, sizeof(directory));

   if (pgmoneta_ends_with(basedir, "/"))
   {
      pgmoneta_snprintf(directory, sizeof(directory), "%sdata", basedir);
   }
   else
   {
      pgmoneta_snprintf(directory, sizeof(directory), "%s/data", basedir);
   }

   if (pgmoneta_manifest_checksum_verify(directory, file_checksums, file_sizes))
   {
      pgmoneta_log_error("Manifest verification failed");
      goto error;
   }
   pgmoneta_art_destroy(file_sizes);
   pgmoneta_art_destroy(file_checksums);
   pgmoneta_free_query_response(response);
   pgmoneta_free_message(msg);
   return 0;

error:
   pgmoneta_art_destroy(file_sizes);
   pgmoneta_art_destroy(file_checksums);
   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   pgmoneta_free_query_response(response);
   if (msg != NULL)
   {
      msg->data = NULL;
   }
   pgmoneta_free_message(msg);
   return 1;
}

int
pgmoneta_receive_archive_stream(int srv, SSL* ssl, int socket, struct stream_buffer* buffer, char* basedir, struct tablespace* tablespaces)
{
   struct query_response* response = NULL;
   struct message* msg = (struct message*)malloc(sizeof(struct message));
   struct tuple* tup = NULL;
   struct tablespace* tblspc = NULL;
   char null_buffer[2 * 512];
   char file_path[MAX_PATH];
   char directory[MAX_PATH];
   char link_path[MAX_PATH];
   char tmp_manifest_file_path[MAX_PATH];
   char manifest_file_path[MAX_PATH];
   char manifest_prefix[MAX_PATH];
   struct art* file_sizes = NULL;
   struct art* file_checksums = NULL;

   memset(file_path, 0, sizeof(file_path));
   memset(directory, 0, sizeof(directory));
   memset(link_path, 0, sizeof(link_path));
   memset(manifest_file_path, 0, sizeof(manifest_file_path));
   memset(tmp_manifest_file_path, 0, sizeof(tmp_manifest_file_path));
   memset(manifest_prefix, 0, sizeof(manifest_prefix));
   memset(null_buffer, 0, 2 * 512);
   char type;
   FILE* file = NULL;

   pgmoneta_art_create(&file_sizes);
   pgmoneta_art_create(&file_checksums);

   if (msg == NULL)
   {
      goto error;
   }

   memset(msg, 0, sizeof(struct message));

   // Receive the second result set
   if (pgmoneta_consume_data_row_messages(srv, ssl, socket, buffer, &response))
   {
      goto error;
   }

   if (response == NULL)
   {
      pgmoneta_log_error("Backup: No tablespace listing was returned");
      goto error;
   }

   // Extract total backup size from tablespace listing
   if (pgmoneta_is_progress_enabled(srv))
   {
      int64_t total_size = 0;
      struct tuple* t = response->tuples;
      while (t != NULL)
      {
         if (t->data[2] != NULL)
         {
            total_size += strtoll(t->data[2], NULL, 10) * 1024;
         }
         t = t->next;
      }
      pgmoneta_progress_set_total(srv, total_size);
      pgmoneta_log_debug("Backup progress: total size %" PRId64 " bytes", total_size);
   }
   while (msg != NULL && msg->kind != 'H')
   {
      if (pgmoneta_consume_copy_stream_start(srv, ssl, socket, buffer, msg) != MESSAGE_STATUS_OK)
      {
         goto error;
      }
      if (msg->kind == 'E' || msg->kind == 'f')
      {
         pgmoneta_log_copyfail_message(msg);
         pgmoneta_log_error_response_message(msg);
         goto error;
      }
      pgmoneta_consume_copy_stream_end(buffer, msg);
   }

   while (msg->kind != 'c')
   {
      if (pgmoneta_consume_copy_stream_start(srv, ssl, socket, buffer, msg) != MESSAGE_STATUS_OK)
      {
         goto error;
      }
      if (msg->kind == 'E' || msg->kind == 'f')
      {
         pgmoneta_log_copyfail_message(msg);
         pgmoneta_log_error_response_message(msg);
         goto error;
      }
      if (msg->kind == 'd')
      {
         type = *((char*)msg->data);
         switch (type)
         {
            case 'n':
            {
               // append two blocks of null buffer and extract the tar file
               if (file != NULL)
               {
                  struct main_configuration* config = (struct main_configuration*)shmem;
                  if (!COMPRESSION_IS_SERVER(config->compression_type) && fwrite(null_buffer, 2 * 512, 1, file) != 1)
                  {
                     pgmoneta_log_error("could not write to file %s", file_path);
                     fflush(file);
                     fclose(file);
                     file = NULL;
                     goto error;
                  }
                  /* fclose() writes the last buffer, so a full disk can show up only here */
                  if (fclose(file) != 0)
                  {
                     pgmoneta_log_error("could not write to file %s: %s", file_path, strerror(errno));
                     file = NULL;
                     goto error;
                  }
                  file = NULL;
                  if (pgmoneta_extract_backup_tar_file(file_path, directory, manifest_prefix, file_checksums, file_sizes))
                  {
                     goto error;
                  }
                  remove(file_path);
               }
               // new tablespace or main directory tar file
               char* archive_name = pgmoneta_read_string(msg->data + 1);
               char* archive_path = pgmoneta_read_string(msg->data + 1 + strlen(archive_name) + 1);

               memset(file_path, 0, sizeof(file_path));
               memset(directory, 0, sizeof(directory));
               char* archive_ext = basebackup_archive_extension();
               // The tablespace order in the second result set is presumably the same as the order in which the server sends tablespaces
               tblspc = tablespaces;
               if (tup == NULL)
               {
                  tup = response->tuples;
               }
               else
               {
                  tup = tup->next;
               }
               if (tup->data[1] == NULL)
               {
                  // main data directory
                  memset(&manifest_prefix[0], 0, sizeof(manifest_prefix));
                  if (pgmoneta_ends_with(basedir, "/"))
                  {
                     pgmoneta_snprintf(file_path, sizeof(file_path), "%sdata/base%s", basedir, archive_ext);
                     pgmoneta_snprintf(directory, sizeof(directory), "%sdata/", basedir);
                  }
                  else
                  {
                     pgmoneta_snprintf(file_path, sizeof(file_path), "%s/data/base%s", basedir, archive_ext);
                     pgmoneta_snprintf(directory, sizeof(directory), "%s/data/", basedir);
                  }
               }
               else
               {
                  // user level tablespace
                  tblspc = tablespaces;
                  while (tblspc != NULL)
                  {
                     if (pgmoneta_compare_string(tblspc->path, archive_path))
                     {
                        tblspc->oid = atoi(tup->data[0]);
                        break;
                     }
                     tblspc = tblspc->next;
                  }
                  pgmoneta_snprintf(manifest_prefix, sizeof(manifest_prefix), "pg_tblspc/%d/", tblspc->oid);
                  if (pgmoneta_ends_with(basedir, "/"))
                  {
                     pgmoneta_snprintf(file_path, sizeof(file_path), "%stblspc_%s/%s%s", basedir, tblspc->name, tblspc->name, archive_ext);
                     pgmoneta_snprintf(directory, sizeof(directory), "%stblspc_%s/", basedir, tblspc->name);
                  }
                  else
                  {
                     pgmoneta_snprintf(file_path, sizeof(file_path), "%s/tblspc_%s/%s%s", basedir, tblspc->name, tblspc->name, archive_ext);
                     pgmoneta_snprintf(directory, sizeof(directory), "%s/tblspc_%s/", basedir, tblspc->name);
                  }
               }
               pgmoneta_mkdir(directory);
               if (pgmoneta_fopen_secure(file_path, "wb", &file))
               {
                  pgmoneta_log_error("Could not create archive tar file");
                  goto error;
               }
               break;
            }
            case 'm':
            {
               // start of manifest, finish off previous data archive receiving
               if (file != NULL)
               {
                  struct main_configuration* config = (struct main_configuration*)shmem;
                  if (!COMPRESSION_IS_SERVER(config->compression_type) && fwrite(null_buffer, 2 * 512, 1, file) != 1)
                  {
                     pgmoneta_log_error("could not write to file %s", file_path);
                     fflush(file);
                     fclose(file);
                     file = NULL;
                     goto error;
                  }
                  /* fclose() writes the last buffer, so a full disk can show up only here */
                  if (fclose(file) != 0)
                  {
                     pgmoneta_log_error("could not write to file %s: %s", file_path, strerror(errno));
                     file = NULL;
                     goto error;
                  }
                  file = NULL;
                  if (pgmoneta_extract_backup_tar_file(file_path, directory, manifest_prefix, file_checksums, file_sizes))
                  {
                     goto error;
                  }
                  remove(file_path);
               }
               if (pgmoneta_ends_with(basedir, "/"))
               {
                  pgmoneta_snprintf(tmp_manifest_file_path, sizeof(tmp_manifest_file_path), "%sdata/%s", basedir, "backup_manifest.tmp");
                  pgmoneta_snprintf(manifest_file_path, sizeof(manifest_file_path), "%sdata/%s", basedir, "backup_manifest");
               }
               else
               {
                  pgmoneta_snprintf(tmp_manifest_file_path, sizeof(tmp_manifest_file_path), "%s/data/%s", basedir, "backup_manifest.tmp");
                  pgmoneta_snprintf(manifest_file_path, sizeof(manifest_file_path), "%s/data/%s", basedir, "backup_manifest");
               }
               if (pgmoneta_fopen_secure(tmp_manifest_file_path, "wb", &file))
               {
                  goto error;
               }
               break;
            }
            case 'd':
            {
               // real data
               if (msg->length <= 1)
               {
                  break;
               }

               if (fwrite(msg->data + 1, msg->length - 1, 1, file) != 1)
               {
                  pgmoneta_log_error("could not write to file %s", file_path);
                  goto error;
               }
               break;
            }
            case 'p':
            {
               if (pgmoneta_is_progress_enabled(srv))
               {
                  int64_t done = pgmoneta_read_int64(msg->data + 1);
                  int64_t total = pgmoneta_progress_get_total(srv);

                  if (done > total)
                  {
                     total = done;
                     pgmoneta_progress_set_total(srv, total);
                  }

                  pgmoneta_progress_update_done(srv, done);
               }
               break;
            }
            default:
            {
               // should not happen, error
               pgmoneta_log_error("Invalid copy out data type");
               goto error;
            }
         }
      }
      pgmoneta_consume_copy_stream_end(buffer, msg);
   }

   if (file != NULL)
   {
      if (fclose(file) != 0)
      {
         pgmoneta_log_error("could not write to file %s: %s", tmp_manifest_file_path, strerror(errno));
         file = NULL;
         goto error;
      }
      file = NULL;
      if (rename(tmp_manifest_file_path, manifest_file_path) != 0)
      {
         pgmoneta_log_error("could not rename file %s to %s", tmp_manifest_file_path, manifest_file_path);
         goto error;
      }
   }

   // update symlink
   tblspc = tablespaces;
   while (tblspc != NULL)
   {
      // update symlink
      memset(link_path, 0, sizeof(link_path));
      memset(directory, 0, sizeof(directory));
      if (pgmoneta_ends_with(basedir, "/"))
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%sdata/pg_tblspc/%d", basedir, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%stblspc_%s/", basedir, tblspc->name);
      }
      else
      {
         pgmoneta_snprintf(link_path, sizeof(link_path), "%s/data/pg_tblspc/%d", basedir, tblspc->oid);
         pgmoneta_snprintf(directory, sizeof(directory), "%s/tblspc_%s/", basedir, tblspc->name);
      }
      unlink(link_path);
      pgmoneta_symlink_file(link_path, directory);
      tblspc = tblspc->next;
   }

   // verify checksum if available
   char dir[MAX_PATH];
   memset(dir, 0, sizeof(dir));
   if (pgmoneta_ends_with(basedir, "/"))
   {
      pgmoneta_snprintf(dir, sizeof(dir), "%sdata", basedir);
   }
   else
   {
      pgmoneta_snprintf(dir, sizeof(dir), "%s/data", basedir);
   }

   if (pgmoneta_manifest_checksum_verify(dir, file_checksums, file_sizes))
   {
      pgmoneta_log_error("Manifest verification failed");
      goto error;
   }

   pgmoneta_free_query_response(response);
   pgmoneta_free_message(msg);
   pgmoneta_art_destroy(file_sizes);
   pgmoneta_art_destroy(file_checksums);
   return 0;

error:
   pgmoneta_close_ssl(ssl);
   if (socket != -1)
   {
      pgmoneta_disconnect(socket);
   }
   if (file != NULL)
   {
      fflush(file);
      fclose(file);
   }
   pgmoneta_free_query_response(response);
   if (msg != NULL)
   {
      msg->data = NULL;
   }
   pgmoneta_free_message(msg);
   pgmoneta_art_destroy(file_sizes);
   pgmoneta_art_destroy(file_checksums);
   return 1;
}

int
pgmoneta_extract_backup_tar_file(char* file_path, char* destination, char* manifest_prefix, struct art* file_checksums, struct art* file_sizes)
{
   char* archive_name = NULL;
   struct archive* a;
   struct archive_entry* entry;
   struct main_configuration* config;
   struct streamer* restore_strm = NULL;
   struct streamer* backup_strm = NULL;
   struct streamer* noop_strm = NULL;
   struct streamer* strm = NULL;
   struct vfile* reader = NULL;
   struct vfile* writer = NULL;
   struct hasher* hasher = NULL;
   char* entry_path_cpy = NULL;
   char buf[10240];
   size_t size = 0;
   la_ssize_t asize = 0;
   bool last_chunk = false;
   char* dest = NULL;
   config = (struct main_configuration*)shmem;

   a = archive_read_new();
   archive_read_support_format_tar(a);

   if (COMPRESSION_IS_SERVER(config->compression_type))
   {
      if (pgmoneta_vfile_create_local(file_path, "r", &reader))
      {
         pgmoneta_log_error("Failed to create reader at %s", file_path);
         goto error;
      }

      if (pgmoneta_streamer_create(STREAMER_MODE_RESTORE, ENCRYPTION_NONE, config->compression_type, &restore_strm))
      {
         pgmoneta_log_error("Failed to create streamer");
         goto error;
      }

      /* PostgreSQL sends a server-lz4 archive as an LZ4 frame, not in pgmoneta's own lz4 block format */
      if (config->compression_type == COMPRESSION_SERVER_LZ4)
      {
         pgmoneta_compressor_destroy(restore_strm->compressor);
         restore_strm->compressor = NULL;
         if (pgmoneta_lz4_frame_decompressor_create(&restore_strm->compressor))
         {
            pgmoneta_log_error("Failed to create the lz4 frame decompressor");
            goto error;
         }
      }

      if (restore_strm->get_dest_file_name(restore_strm, file_path, &archive_name))
      {
         pgmoneta_log_error("Failed to get destination file name for %s", file_path);
         goto error;
      }

      if (pgmoneta_vfile_create_local(archive_name, "wb", &writer))
      {
         pgmoneta_log_error("Failed to create writer at %s", archive_name);
         goto error;
      }

      pgmoneta_streamer_add_destination(restore_strm, writer);
      do
      {
         if (reader->read(reader, buf, sizeof(buf), &size, &last_chunk))
         {
            pgmoneta_log_error("Failed to read from reader");
            goto error;
         }
         if (pgmoneta_streamer_write(restore_strm, buf, size, last_chunk))
         {
            pgmoneta_log_error("Failed to stream");
            goto error;
         }
      }
      while (!last_chunk);

      // close reader and stream to flush the data
      pgmoneta_vfile_destroy(reader);
      pgmoneta_streamer_destroy(restore_strm);
      reader = NULL;
      restore_strm = NULL;
      writer = NULL;
   }
   else
   {
      archive_name = pgmoneta_append(archive_name, file_path);
   }

   pgmoneta_streamer_create(STREAMER_MODE_NONE, ENCRYPTION_NONE, COMPRESSION_NONE, &noop_strm);
   pgmoneta_streamer_create(STREAMER_MODE_BACKUP, config->common.encryption, config->compression_type, &backup_strm);

   // open tar file in a suitable buffer size, I'm using 10240 here
   if (archive_read_open_filename(a, archive_name, 10240) != ARCHIVE_OK)
   {
      pgmoneta_log_error("Failed to open the tar file for reading");
      goto error;
   }

   while (archive_read_next_header(a, &entry) == ARCHIVE_OK)
   {
      char dst_path[MAX_PATH];
      memset(dst_path, 0, sizeof(dst_path));
      char* entry_path = (char*)archive_entry_pathname(entry);
      mode_t type = (mode_t)archive_entry_filetype(entry);

      if (!entry_path)
      {
         pgmoneta_log_error("untar: getting empty entry name");
         goto error;
      }

      if (pgmoneta_ends_with(destination, "/"))
      {
         pgmoneta_snprintf(dst_path, sizeof(dst_path), "%s%s", destination, entry_path);
      }
      else
      {
         pgmoneta_snprintf(dst_path, sizeof(dst_path), "%s/%s", destination, entry_path);
      }

      if (type == AE_IFDIR)
      {
         if (pgmoneta_mkdir(dst_path))
         {
            pgmoneta_log_error("Failed to create directory for %s", dest);
            goto error;
         }
         continue;
      }

      dest = pgmoneta_append(dest, dst_path);
      if (pgmoneta_mkdir(dirname(dest)))
      {
         pgmoneta_log_error("Failed to create directory for %s", dest);
         goto error;
      }
      free(dest);
      dest = NULL;

      if (type == AE_IFLNK)
      {
         char* target = (char*)archive_entry_symlink(entry);
         char* link_path = NULL;

         if (target == NULL)
         {
            pgmoneta_log_error("untar: getting empty target");
            goto error;
         }

         link_path = pgmoneta_remove_suffix(dst_path, "/");
         if (pgmoneta_symlink_file(link_path != NULL ? link_path : dst_path, target))
         {
            pgmoneta_log_error("Failed to create symlink from %s to %s", dst_path, target);
            free(link_path);
            goto error;
         }
         free(link_path);
      }
      else if (type == AE_IFREG)
      {
         if (pgmoneta_ends_with(dst_path, "backup_label") || pgmoneta_ends_with(dst_path, "backup_manifest"))
         {
            strm = noop_strm;
         }
         else
         {
            strm = backup_strm;
         }

         if (strm->get_dest_file_name(strm, dst_path, &dest))
         {
            goto error;
         }
         if (pgmoneta_vfile_create_local(dest, "wb", &writer))
         {
            pgmoneta_log_error("Failed to create writer at %s", dst_path);
            goto error;
         }

         if (pgmoneta_hasher_create("SHA512", &hasher))
         {
            pgmoneta_log_error("Failed to create SHA512 hasher at %s", entry_path);
            goto error;
         }
         pgmoneta_streamer_add_destination(strm, writer);

         do
         {
            asize = archive_read_data(a, buf, sizeof(buf));
            if (asize < 0)
            {
               pgmoneta_log_error("Failed to untar data: %s", archive_error_string(a));
               goto error;
            }
            if (pgmoneta_hasher_update(hasher, buf, (size_t)asize, asize == 0))
            {
               pgmoneta_log_error("Failed to hash data at entry %s", entry_path);
               goto error;
            }
            if (pgmoneta_streamer_write(strm, buf, (size_t)asize, asize == 0))
            {
               pgmoneta_log_error("Failed to stream data at entry %s", entry_path);
               goto error;
            }
         }
         while (asize > 0);

         if (manifest_prefix != NULL)
         {
            entry_path_cpy = pgmoneta_append(entry_path_cpy, manifest_prefix);
         }

         entry_path_cpy = pgmoneta_append(entry_path_cpy, entry_path);
         pgmoneta_art_insert(file_sizes, entry_path_cpy, (uintptr_t)strm->written, ValueUInt64);
         pgmoneta_art_insert(file_checksums, entry_path_cpy, (uintptr_t)hasher->hash, ValueString);

         free(dest);
         dest = NULL;
         pgmoneta_streamer_reset(strm);
         strm = NULL;
         writer = NULL;
         pgmoneta_hasher_destroy(hasher);
         hasher = NULL;
         free(entry_path_cpy);
         entry_path_cpy = NULL;
      }
      else
      {
         pgmoneta_log_warn("Unrecognized entry type: %d, path %s", type, dst_path);
         archive_read_data_skip(a);
         continue;
      }
   }

   free(dest);

   archive_read_close(a);
   remove(archive_name);
   free(archive_name);

   archive_read_free(a);
   pgmoneta_streamer_destroy(restore_strm);
   pgmoneta_streamer_destroy(backup_strm);
   pgmoneta_streamer_destroy(noop_strm);
   pgmoneta_vfile_destroy(reader);
   pgmoneta_hasher_destroy(hasher);
   free(entry_path_cpy);
   return 0;

error:
   free(archive_name);
   free(dest);

   archive_read_close(a);
   archive_read_free(a);
   pgmoneta_streamer_destroy(restore_strm);
   pgmoneta_streamer_destroy(backup_strm);
   pgmoneta_streamer_destroy(noop_strm);
   pgmoneta_vfile_destroy(reader);
   pgmoneta_hasher_destroy(hasher);
   free(entry_path_cpy);
   return 1;
}

static char*
basebackup_archive_extension(void)
{
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (config == NULL)
   {
      return ".tar";
   }

   switch (config->compression_type)
   {
      case COMPRESSION_SERVER_GZIP:
         return ".tar.gz";
      case COMPRESSION_SERVER_ZSTD:
         return ".tar.zstd";
      case COMPRESSION_SERVER_LZ4:
         return ".tar.lz4";
      default:
         return ".tar";
   }
}
