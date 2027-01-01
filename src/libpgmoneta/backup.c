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
#include <pgmoneta.h>
#include <aes.h>
#include <art.h>
#include <backup.h>
#include <compression.h>
#include <delete.h>
#include <info.h>
#include <job.h>
#include <logging.h>
#include <management.h>
#include <network.h>
#include <progress.h>
#include <security.h>
#include <utils.h>
#include <wal.h>
#include <workflow.h>
#include <value.h>

/* system */
#include <unistd.h>

/* Check that a backup, and every earlier backup it depends on, is valid */
static bool
is_chain_valid(int server, struct backup* backup, int number_of_backups)
{
   struct backup current = *backup;
   struct backup* parent = NULL;

   /* A chain can't have more members than there are backups */
   for (int i = 0; i < number_of_backups; i++)
   {
      if (current.valid != VALID_TRUE)
      {
         return false;
      }

      if (current.type == TYPE_FULL)
      {
         return true;
      }

      if (pgmoneta_get_backup_parent(server, &current, &parent))
      {
         return false;
      }

      current = *parent;
      free(parent);
   }

   return false;
}

void
pgmoneta_backup(int client_fd, int server, uint8_t compression, uint8_t encryption, struct json* payload)
{
   bool active = false;
   bool locked = false;
   char date_str[128];
   char* date = NULL;
   char* elapsed = NULL;
   char* incremental = NULL;
   char* incremental_base = NULL;
   struct tm* time_info;
   struct timespec start_t;
   struct timespec end_t;
   time_t curr_t;
   double total_seconds;
   char* en = NULL;
   int ec = -1;
   int backup_index = -1;
   char* server_backup = NULL;
   char* root = NULL;
   char* d = NULL;
   char* incomplete = NULL;
   FILE* marker = NULL;
   char* backup_data = NULL;
   bool backup_incremental = false;
   int number_of_backups = 0;
   struct backup** backups = NULL;
   struct workflow* workflow = NULL;
   struct art* nodes = NULL;
   struct backup* backup = NULL;
   struct backup* child = NULL;
   struct json* req = NULL;
   struct json* response = NULL;
   struct json* hdr = NULL;
   struct main_configuration* config;
   enum value_type async_type = ValueBool;
   bool async = false;

   pgmoneta_start_logging();

   config = (struct main_configuration*)shmem;

   if (!config->common.servers[server].valid)
   {
      ec = MANAGEMENT_ERROR_BACKUP_INVALID;
      pgmoneta_log_error("Backup: Server %s is not in a valid configuration", config->common.servers[server].name);
      goto error;
   }

   if (config->common.servers[server].wal_streaming <= 0)
   {
      ec = MANAGEMENT_ERROR_BACKUP_WAL;
      pgmoneta_log_error("Backup: Server %s is not WAL streaming", config->common.servers[server].name);
      goto error;
   }

   if (!atomic_compare_exchange_strong(&config->common.servers[server].repository, &active, true))
   {
      ec = MANAGEMENT_ERROR_BACKUP_ACTIVE;
      pgmoneta_log_info("Backup: Server %s is active", config->common.servers[server].name);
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
   config->common.servers[server].active_backup = true;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   req = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   incremental = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_BACKUP);

   /* labels have second resolution: never reuse the directory of an existing backup */
   while (true)
   {
      char* existing = NULL;
      bool taken = false;

      curr_t = time(NULL);
      memset(&date_str[0], 0, sizeof(date_str));
      time_info = localtime(&curr_t);
      strftime(&date_str[0], sizeof(date_str), "%Y%m%d%H%M%S", time_info);

      existing = pgmoneta_get_server_backup_identifier(server, &date_str[0]);
      taken = pgmoneta_exists(existing);
      free(existing);

      if (!taken)
      {
         break;
      }

      SLEEP(100000000L);
   }

   hdr = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_HEADER);

   date = pgmoneta_append(date, &date_str[0]);

   d = pgmoneta_get_server_backup(server);
   if (d != NULL && !pgmoneta_mkdir(d))
   {
      incomplete = pgmoneta_format_and_append(NULL, "%s%s%s", d, &date_str[0], BACKUP_INCOMPLETE_SUFFIX);
   }

   if (incomplete == NULL || pgmoneta_fopen_secure(incomplete, "w", &marker))
   {
      pgmoneta_log_error("Backup: Could not mark %s/%s as incomplete", config->common.servers[server].name, &date_str[0]);
      goto error;
   }
   fclose(marker);

   if (pgmoneta_art_create(&nodes))
   {
      goto error;
   }

   if (pgmoneta_workflow_nodes(server, date, nodes, &backup))
   {
      goto error;
   }

   backup_data = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA);
   server_backup = (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP);
   root = pgmoneta_get_server_backup_identifier(server, date);

   if (incremental != NULL)
   {
      backup_incremental = false;
      if (config->common.servers[server].version < 14)
      {
         pgmoneta_log_error("Incremental backup not supported for server %s at version %d",
                            config->common.servers[server].name, config->common.servers[server].version);
         goto error;
      }
      else
      {
         backup_incremental = true;
      }
   }

   if (backup_incremental)
   {
      if (pgmoneta_load_infos(server_backup, &number_of_backups, &backups))
      {
         ec = MANAGEMENT_ERROR_BACKUP_NOBACKUPS;
         goto error;
      }

      if (number_of_backups == 0)
      {
         ec = MANAGEMENT_ERROR_BACKUP_NOBACKUPS;
         goto error;
      }

      if (pgmoneta_compare_string(incremental, "oldest"))
      {
         backup_index = 0;
      }
      else if (pgmoneta_compare_string(incremental, "latest") || pgmoneta_compare_string(incremental, "newest"))
      {
         backup_index = number_of_backups - 1;
      }
      else
      {
         for (int i = 0; backup_index == -1 && i < number_of_backups; i++)
         {
            if (pgmoneta_compare_string(backups[i]->label, incremental))
            {
               backup_index = i;
            }
         }
      }

      if (backup_index == -1)
      {
         ec = MANAGEMENT_ERROR_BACKUP_NOBACKUPS;
         pgmoneta_log_error("Backup: No incremental identifier for %s/%s", config->common.servers[server].name, incremental);
         goto error;
      }

      if (!is_chain_valid(server, backups[backup_index], number_of_backups))
      {
         ec = MANAGEMENT_ERROR_BACKUP_INVALID_PARENT;
         pgmoneta_log_error("Backup: %s/%s or an earlier backup in its chain is not valid", config->common.servers[server].name, backups[backup_index]->label);
         goto error;
      }

      if (pgmoneta_get_backup_child(server, backups[backup_index], &child))
      {
         ec = MANAGEMENT_ERROR_BACKUP_NOCHILD;
         pgmoneta_log_error("Backup: Unable to scan for children for %s/%s", config->common.servers[server].name, incremental);
         goto error;
      }

      if (child != NULL)
      {
         ec = MANAGEMENT_ERROR_BACKUP_ALREADYCHILD;
         pgmoneta_log_error("Backup: Already an incremental backup for %s/%s", config->common.servers[server].name, incremental);
         goto error;
      }

      incremental_base = pgmoneta_get_server_backup_identifier(server, backups[backup_index]->label);

      pgmoneta_art_insert(nodes, NODE_INCREMENTAL_BASE, (uintptr_t)incremental_base, ValueString);
      pgmoneta_art_insert(nodes, NODE_INCREMENTAL_LABEL, (uintptr_t)backups[backup_index]->label, ValueString);

      workflow = pgmoneta_workflow_create(WORKFLOW_TYPE_INCREMENTAL_BACKUP, NULL);
   }
   else
   {
      workflow = pgmoneta_workflow_create(WORKFLOW_TYPE_BACKUP, NULL);
   }

   pgmoneta_mkdir(root);

   pgmoneta_progress_setup(server, workflow, nodes,
                           backup_incremental ? WORKFLOW_TYPE_INCREMENTAL_BACKUP : WORKFLOW_TYPE_BACKUP);

   async = (bool)pgmoneta_json_get_typed(hdr, MANAGEMENT_ARGUMENT_ASYNC, &async_type);

   if (async)
   {
      int error = 0;
      struct json* async_response = NULL;
      struct json* async_payload = NULL;
      struct timespec job_start_t;

      if (pgmoneta_job_init(server, backup_incremental ? WORKFLOW_TYPE_INCREMENTAL_BACKUP : WORKFLOW_TYPE_BACKUP))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      /* Return back the job initialization response */

      if (pgmoneta_json_clone(payload, &async_payload))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      if (pgmoneta_management_create_response(async_payload, server, &async_response))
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
         error = MANAGEMENT_ERROR_BACKUP_NETWORK;
         pgmoneta_log_error("Backup: Error sending async response for %s", config->common.servers[server].name);
         goto job_error;
      }

      pgmoneta_json_destroy(async_payload);
      pgmoneta_disconnect(client_fd);

      pgmoneta_job_update_state(server, JOB_STATE_RUNNING);
job_error:
      if (error != 0)
      {
         /* Disable async on error */
         async = false;
         pgmoneta_job_cleanup(server);
         pgmoneta_json_destroy(async_payload);
         ec = error;
         goto error;
      }
   }

   if (pgmoneta_workflow_execute(workflow, nodes, &en, &ec))
   {
      goto error;
   }

   if (locked && pgmoneta_is_progress_enabled(server))
   {
      pgmoneta_progress_teardown(server);
   }

   backup->backup_size = pgmoneta_directory_size(backup_data);

   if (pgmoneta_save_info(server_backup, backup))
   {
      ec = MANAGEMENT_ERROR_BACKUP_ERROR;
      goto error;
   }

   if (pgmoneta_management_create_response(payload, server, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      goto error;
   }

   if (pgmoneta_load_info(server_backup, date, &backup))
   {
      ec = MANAGEMENT_ERROR_BACKUP_ERROR;
      goto error;
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[server].name, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)date, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUP_SIZE, (uintptr_t)backup->backup_size, ValueUInt64);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_RESTORE_SIZE, (uintptr_t)backup->restore_size, ValueUInt64);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BIGGEST_FILE_SIZE, (uintptr_t)backup->biggest_file_size, ValueUInt64);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_COMPRESSION, (uintptr_t)backup->compression, ValueInt32);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_ENCRYPTION, (uintptr_t)backup->encryption, ValueInt32);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_VALID, (uintptr_t)backup->valid, ValueInt8);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_INCREMENTAL, (uintptr_t)backup->type, ValueBool);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_INCREMENTAL_PARENT, (uintptr_t)backup->parent_label, ValueString);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   backup->total_elapsed_time = total_seconds;
   if (pgmoneta_save_info(server_backup, backup))
   {
      ec = MANAGEMENT_ERROR_BACKUP_ERROR;
      goto error;
   }

   /* The backup is complete, so nothing after this may remove it */
   pgmoneta_delete_file(incomplete, NULL);
   if (pgmoneta_exists(incomplete))
   {
      ec = MANAGEMENT_ERROR_BACKUP_ERROR;
      pgmoneta_log_error("Backup: Could not remove %s", incomplete);
      goto error;
   }

   if (async)
   {
      struct json* outcome = NULL;
      pgmoneta_job_update_state(server, JOB_STATE_COMPLETED);
      pgmoneta_job_update_phase(server, PHASE_NONE);
      if (pgmoneta_management_create_outcome_success(payload, start_t, end_t, &outcome))
      {
         ec = MANAGEMENT_ERROR_BACKUP_ERROR;
         goto error;
      }
      if (pgmoneta_job_finish(server, payload))
      {
         ec = MANAGEMENT_ERROR_BACKUP_ERROR;
         pgmoneta_log_error("Backup: Error writing response for %s", config->common.servers[server].name);
         goto error;
      }
   }
   else if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      pgmoneta_log_error("Backup: Error sending response for %s", config->common.servers[server].name);
   }

   pgmoneta_log_info("Backup: %s/%s (Elapsed: %s)", config->common.servers[server].name, date, elapsed);

   pgmoneta_wal_server_compress_encrypt(server, NULL, NULL);

   if (locked)
   {
      config->common.servers[server].active_backup = false;
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   pgmoneta_art_destroy(nodes);

   free(date);
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(child);
   free(elapsed);
   free(root);
   free(incremental_base);
   free(d);
   free(incomplete);

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   pgmoneta_stop_logging();

   exit(0);

error:

   if (locked && pgmoneta_is_progress_enabled(server))
   {
      pgmoneta_progress_teardown(server);
   }

   pgmoneta_management_response_error_with_nodes(NULL, client_fd, config->common.servers[server].name,
                                                 ec != -1 ? ec : MANAGEMENT_ERROR_BACKUP_ERROR,
                                                 en != NULL ? en : WORKFLOW_NAME_BACKUP, compression, encryption, payload, nodes);

   if (locked && pgmoneta_exists(incomplete))
   {
      pgmoneta_delete_incomplete_backups(server);
   }

   if (locked)
   {
      config->common.servers[server].active_backup = false;
      config->common.servers[server].repository_pid = 0;
      atomic_store(&config->common.servers[server].repository, false);
   }

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   pgmoneta_art_destroy(nodes);

   free(date);
   free(child);
   free(elapsed);
   free(root);
   free(incremental_base);
   free(d);
   free(incomplete);

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   pgmoneta_stop_logging();

   exit(1);
}

void
pgmoneta_list_backup(int client_fd, int server, uint8_t compression, uint8_t encryption, struct json* payload)
{
   char* d = NULL;
   char* wal_dir = NULL;
   char* elapsed = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   char* en = NULL;
   int ec = -1;
   int32_t number_of_backups = 0;
   struct backup** backups = NULL;
   uint64_t wal = 0;
   uint64_t delta = 0;
   struct json* response = NULL;
   struct deque* jl = NULL;
   struct json* j = NULL;
   struct json* bcks = NULL;
   struct deque_iterator* diter = NULL;
   struct main_configuration* config;
   struct json* request = NULL;
   char* sort_order = NULL;
   bool sort_desc = false;

   config = (struct main_configuration*)shmem;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_deque_create(false, &jl))
   {
      ec = MANAGEMENT_ERROR_LIST_BACKUP_DEQUE_CREATE;
      pgmoneta_log_error("List backup: Error creating the deque for %s", config->common.servers[server].name);
      goto error;
   }

   d = pgmoneta_get_server_backup(server);
   wal_dir = pgmoneta_get_server_wal(server);

   if (pgmoneta_load_infos(d, &number_of_backups, &backups))
   {
      ec = MANAGEMENT_ERROR_LIST_BACKUP_BACKUPS;
      pgmoneta_log_error("List backup: Unable to get backups for %s", config->common.servers[server].name);
      goto error;
   }

   request = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   if (request != NULL)
   {
      sort_order = (char*)pgmoneta_json_get(request, MANAGEMENT_ARGUMENT_SORT);
      if (sort_order != NULL)
      {
         // Only accept valid sort orders: "asc" or "desc"
         if (pgmoneta_compare_string(sort_order, "desc"))
         {
            sort_desc = true;
         }
         else if (pgmoneta_compare_string(sort_order, "asc"))
         {
            sort_desc = false;
         }
         else
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_INVALID_SORT;
            pgmoneta_log_warn("List backup: Invalid sort order '%s', using valid sort orders: \"asc\" or \"desc\"", sort_order);
            goto error;
         }

         // Sort the backups array based on timestamps (label)
         pgmoneta_sort_backups(backups, number_of_backups, sort_desc);
      }
   }

   for (int i = 0; i < number_of_backups; i++)
   {
      if (backups[i] != NULL)
      {
         if (pgmoneta_json_create(&j))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[server].name, ValueString))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)backups[i]->label, ValueString))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_KEEP, (uintptr_t)backups[i]->keep, ValueBool))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_VALID, (uintptr_t)backups[i]->valid, ValueInt8))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_BACKUP_SIZE, (uintptr_t)backups[i]->backup_size, ValueUInt64))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_RESTORE_SIZE, (uintptr_t)backups[i]->restore_size, ValueUInt64))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_BIGGEST_FILE_SIZE, (uintptr_t)backups[i]->biggest_file_size, ValueUInt64))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_COMPRESSION, (uintptr_t)backups[i]->compression, ValueInt32))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_ENCRYPTION, (uintptr_t)backups[i]->encryption, ValueInt32))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_COMMENTS, (uintptr_t)backups[i]->comments, ValueString))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_INCREMENTAL, (uintptr_t)backups[i]->type, ValueBool))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_INCREMENTAL_PARENT, (uintptr_t)backups[i]->parent_label, ValueString))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         wal = pgmoneta_number_of_wal_files(wal_dir, &backups[i]->wal[0], NULL);
         wal *= config->common.servers[server].wal_size;

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_WAL, (uintptr_t)wal, ValueUInt64))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            pgmoneta_log_error("List backup: Error creating a JSON value for %s", config->common.servers[server].name);
            goto error;
         }

         delta = 0;

         if (i > 0)
         {
            delta = pgmoneta_number_of_wal_files(wal_dir, &backups[i - 1]->wal[0], &backups[i]->wal[0]);
            delta *= config->common.servers[server].wal_size;
         }

         if (pgmoneta_json_put(j, MANAGEMENT_ARGUMENT_DELTA, (uintptr_t)delta, ValueUInt64))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            goto error;
         }

         if (pgmoneta_deque_add(jl, NULL, (uintptr_t)j, ValueJSON))
         {
            ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
            goto error;
         }

         j = NULL;
      }
   }

   if (pgmoneta_management_create_response(payload, server, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      goto error;
   }

   if (pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_NUMBER_OF_BACKUPS, (uintptr_t)number_of_backups, ValueUInt32))
   {
      ec = MANAGEMENT_ERROR_LIST_BACKUP_JSON_VALUE;
      goto error;
   }

   if (pgmoneta_json_create(&bcks))
   {
      goto error;
   }

   if (pgmoneta_deque_iterator_create(jl, &diter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(diter))
   {
      pgmoneta_json_append(bcks, (uintptr_t)pgmoneta_value_data(diter->value), ValueJSON);
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[server].name, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUPS, (uintptr_t)bcks, ValueJSON);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_LIST_BACKUP_NETWORK;
      pgmoneta_log_error("List backup: Error sending response for %s", config->common.servers[server].name);
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);
   pgmoneta_log_info("List backup: %s (Elapsed: %s)", config->common.servers[server].name, elapsed);

   pgmoneta_json_destroy(payload);

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   free(d);
   free(wal_dir);
   free(elapsed);

   pgmoneta_disconnect(client_fd);

   pgmoneta_stop_logging();

   exit(0);

error:

   pgmoneta_management_response_error(NULL, client_fd, config->common.servers[server].name,
                                      ec != -1 ? ec : MANAGEMENT_ERROR_LIST_BACKUP_ERROR, en != NULL ? en : WORKFLOW_NAME_BACKUP,
                                      compression, encryption, payload);

   pgmoneta_json_destroy(payload);

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   free(d);
   free(wal_dir);
   free(elapsed);

   pgmoneta_disconnect(client_fd);

   pgmoneta_stop_logging();

   exit(1);
}

void
pgmoneta_delete_backup(int client_fd, int srv, uint8_t compression, uint8_t encryption, struct json* payload)
{
   bool active = false;
   bool locked = false;
   char* identifier = NULL;
   char* elapsed = NULL;
   bool force = false;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   int ec = -1;
   char* en = NULL;
   struct json* req = NULL;
   struct json* response = NULL;
   struct json* hdr = NULL;
   struct workflow* workflow = NULL;
   struct art* nodes = NULL;
   struct backup* backup = NULL;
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

   if (pgmoneta_art_create(&nodes))
   {
      goto error;
   }
   req = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   hdr = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_HEADER);
   identifier = (char*)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_BACKUP);
   force = (bool)pgmoneta_json_get(req, MANAGEMENT_ARGUMENT_FORCE);
   pgmoneta_art_insert(nodes, NODE_FORCE, (uintptr_t)force, ValueBool);
   if (pgmoneta_workflow_nodes(srv, identifier, nodes, &backup))
   {
      goto error;
   }

   if (!atomic_compare_exchange_strong(&config->common.servers[srv].repository, &active, true))
   {
      ec = MANAGEMENT_ERROR_DELETE_BACKUP_ACTIVE;
      pgmoneta_log_info("Delete: Server %s is active", config->common.servers[srv].name);
      pgmoneta_log_debug("Backup=%s, Restore=%s, Archive=%s, Delete=%s, Retention=%s",
                         config->common.servers[srv].active_backup ? "Yes" : "No",
                         config->common.servers[srv].active_restore ? "Yes" : "No",
                         config->common.servers[srv].active_archive ? "Yes" : "No",
                         config->common.servers[srv].active_delete ? "Yes" : "No",
                         config->common.servers[srv].active_retention ? "Yes" : "No");
      goto error;
   }

   config->common.servers[srv].active_delete = true;
   locked = true;
   config->common.servers[srv].repository_pid = getpid();

   workflow = pgmoneta_workflow_create(WORKFLOW_TYPE_DELETE_BACKUP, backup);

   async = (bool)pgmoneta_json_get_typed(hdr, MANAGEMENT_ARGUMENT_ASYNC, &async_type);
   if (async)
   {
      int error = 0;
      struct json* async_response = NULL;
      struct json* async_payload = NULL;
      struct timespec job_start_t;

      if (pgmoneta_job_init(srv, WORKFLOW_TYPE_DELETE_BACKUP))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      if (pgmoneta_json_clone(payload, &async_payload) ||
          pgmoneta_management_create_response(async_payload, srv, &async_response))
      {
         error = MANAGEMENT_ERROR_ALLOCATION;
         goto job_error;
      }

      if (pgmoneta_job_add_async_data(srv, async_response))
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
         error = MANAGEMENT_ERROR_DELETE_NETWORK;
         pgmoneta_log_error("Delete: Error sending async response for %s", config->common.servers[srv].name);
         goto job_error;
      }

      pgmoneta_json_destroy(async_payload);
      pgmoneta_disconnect(client_fd);
      pgmoneta_job_update_state(srv, JOB_STATE_RUNNING);

job_error:
      if (error != 0)
      {
         async = false;
         pgmoneta_job_cleanup(srv);
         pgmoneta_json_destroy(async_payload);
         ec = error;
         goto error;
      }
   }

   if (pgmoneta_workflow_execute(workflow, nodes, &en, &ec))
   {
      goto error;
   }
   if (pgmoneta_management_create_response(payload, srv, &response))
   {
      ec = MANAGEMENT_ERROR_ALLOCATION;
      goto error;
   }

   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_SERVER, (uintptr_t)config->common.servers[srv].name, ValueString);
   pgmoneta_json_put(response, MANAGEMENT_ARGUMENT_BACKUP, (uintptr_t)pgmoneta_art_search(nodes, NODE_LABEL), ValueString);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (async)
   {
      struct json* outcome = NULL;
      pgmoneta_job_update_state(srv, JOB_STATE_COMPLETED);
      pgmoneta_job_update_phase(srv, PHASE_NONE);
      if (pgmoneta_management_create_outcome_success(payload, start_t, end_t, &outcome) ||
          pgmoneta_job_finish(srv, payload))
      {
         ec = MANAGEMENT_ERROR_DELETE_BACKUP_ERROR;
         goto error;
      }
   }
   else if (pgmoneta_management_response_ok(NULL, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_DELETE_NETWORK;
      pgmoneta_log_error("Delete: Error sending response for %s", config->common.servers[srv].name);
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("Delete: %s/%s (Elapsed: %s)", config->common.servers[srv].name,
                     (char*)pgmoneta_art_search(nodes, NODE_LABEL), elapsed);

   free(elapsed);

   pgmoneta_art_destroy(nodes);

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   if (locked)
   {
      config->common.servers[srv].active_delete = false;
      config->common.servers[srv].repository_pid = 0;
      atomic_store(&config->common.servers[srv].repository, false);
   }

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   pgmoneta_stop_logging();

   exit(0);

error:

   pgmoneta_management_response_error_with_nodes(NULL, client_fd, config->common.servers[srv].name,
                                                 ec != -1 ? ec : MANAGEMENT_ERROR_DELETE_BACKUP_ERROR, en != NULL ? en : WORKFLOW_NAME_DELETE_BACKUP,
                                                 compression, encryption, payload, nodes);

   pgmoneta_art_destroy(nodes);

   pgmoneta_json_destroy(payload);

   pgmoneta_workflow_destroy(workflow);

   if (locked)
   {
      config->common.servers[srv].active_delete = false;
      config->common.servers[srv].repository_pid = 0;
      atomic_store(&config->common.servers[srv].repository, false);
   }

   if (!async)
   {
      pgmoneta_disconnect(client_fd);
   }

   pgmoneta_stop_logging();

   exit(1);
}

int
pgmoneta_get_max_rate(int server)
{
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (config->common.servers[server].max_rate != -1)
   {
      return config->common.servers[server].max_rate;
   }

   return config->max_rate;
}

bool
pgmoneta_is_backup_valid(int server, char* identifier)
{
   bool result = false;
   char* d = NULL;
   char* base = NULL;
   char* sha = NULL;
   struct backup* bck = NULL;

   d = pgmoneta_get_server_backup(server);

   if (pgmoneta_load_info(d, identifier, &bck))
   {
      goto error;
   }

   result = pgmoneta_is_backup_struct_valid(server, bck);

   free(base);
   free(sha);
   free(d);

   return result;

error:

   free(sha);
   free(base);
   free(d);

   return false;
}

bool
pgmoneta_is_backup_struct_valid(int server, struct backup* backup)
{
   bool result = false;
   char* base = NULL;
   char* sha = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   if (backup != NULL)
   {
      base = pgmoneta_get_server_backup_identifier(server, backup->label);

      if (backup->valid == VALID_TRUE)
      {
         sha = pgmoneta_append(sha, base);
         if (!pgmoneta_ends_with(sha, "/"))
         {
            sha = pgmoneta_append_char(sha, '/');
         }
         sha = pgmoneta_append(sha, "backup.sha512");

         result = pgmoneta_exists(sha);
      }
   }

   if (!result)
   {
      if (backup != NULL)
      {
         backup->valid = VALID_FALSE;
      }

      pgmoneta_log_error("Backup isn't valid: %s/%s",
                         config->common.servers[server].name,
                         backup != NULL ? backup->label : "NULL");
   }

   free(base);
   free(sha);

   return result;
}

static int
resolve_backup_for_target(int server, uint64_t lsn, time_t time_val, unsigned int timeline, char* label)
{
   char* backup_dir = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;
   struct backup* bck = NULL;
   int idx = -1;
   char* l = NULL;

   backup_dir = pgmoneta_get_server_backup(server);

   if (pgmoneta_load_infos(backup_dir, &number_of_backups, &backups))
   {
      pgmoneta_log_error("Unable to get backups for server %d", server);
      goto error;
   }

   /* Sort newest first so the first match is the latest backup containing the target */
   pgmoneta_sort_backups(backups, number_of_backups, true);

   for (int i = 0; i < number_of_backups; i++)
   {
      bck = backups[i];

      if (bck->valid == VALID_TRUE)
      {
         if (lsn > 0)
         {
            uint64_t start_lsn = pgmoneta_get_lsn(bck->start_lsn_hi32, bck->start_lsn_lo32);
            if (start_lsn <= lsn)
            {
               idx = i;
               break;
            }
         }
         else if (time_val > 0)
         {
            struct tm tm_val;
            time_t bck_time;

            memset(&tm_val, 0, sizeof(struct tm));
            if (strptime(bck->label, "%Y%m%d%H%M%S", &tm_val) != NULL)
            {
               tm_val.tm_isdst = -1;
               bck_time = mktime(&tm_val);
               if (bck_time <= time_val)
               {
                  idx = i;
                  break;
               }
            }
         }
         else if (timeline > 0)
         {
            if (bck->start_timeline == timeline)
            {
               idx = i;
               break;
            }
         }
      }
   }

   if (idx == -1)
   {
      pgmoneta_log_error("No backup found for requested target");
      goto error;
   }

   l = pgmoneta_append(l, backups[idx]->label);
   memcpy(label, l, strlen(l) + 1);
   free(l);
   l = NULL;

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);

   return 0;

error:

   free(l);

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);
   free(backup_dir);

   return 1;
}

int
pgmoneta_get_backup_identifier(int server, char* identifier, struct art* nodes __attribute__((unused)), char* label)
{
   uint64_t lsn = 0;
   time_t time_val = 0;
   unsigned int timeline = 0;
   char* value = NULL;
   char* l = NULL;

   if (identifier == NULL || strlen(identifier) == 0)
   {
      goto error;
   }

   if (pgmoneta_starts_with(identifier, "target-lsn:"))
   {
      value = identifier + 11;
      lsn = pgmoneta_lsn_from_string(value);

      if (lsn == 0)
      {
         pgmoneta_log_error("Invalid LSN: %s", value);
         goto error;
      }
   }
   else if (pgmoneta_starts_with(identifier, "target-time:"))
   {
      value = identifier + 12;
      time_val = pgmoneta_timestamp_from_string(value);

      if (time_val == 0)
      {
         pgmoneta_log_error("Invalid timestamp: %s", value);
         goto error;
      }
   }
   else if (pgmoneta_starts_with(identifier, "target-tli:"))
   {
      value = identifier + 11;
      timeline = atoi(value);

      if (timeline == 0)
      {
         pgmoneta_log_error("Invalid timeline: %s", value);
         goto error;
      }
   }
   else
   {
      l = pgmoneta_append(l, identifier);
      memcpy(label, l, strlen(l) + 1);
      free(l);
      l = NULL;

      return 0;
   }

   return resolve_backup_for_target(server, lsn, time_val, timeline, label);

error:

   return 1;
}
