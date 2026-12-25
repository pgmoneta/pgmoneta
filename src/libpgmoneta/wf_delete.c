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
#include <backup.h>
#include <link.h>
#include <logging.h>
#include <management.h>
#include <restore.h>
#include <security.h>
#include <storage.h>
#include <utils.h>
#include <value.h>
#include <verify.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>

static int relink_newer_backups(int server, struct backup** backups, int number_of_backups, int index, int next_index);
static int save_hashes(int server, char* label, char* child);
static int move_hashes(int server, char* label, char* child);
static int relink_and_wait(char* from, char* to, struct workers** workers, struct art* nodes);

static char* delete_name(void);
static int delete_backup_execute(char*, struct art*);

static int delete_backup(int server, int index, struct backup* backup, int number_of_backups, struct backup** backups, struct art* nodes);

struct workflow*
pgmoneta_create_delete_backup(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &delete_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &delete_backup_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

static char*
delete_name(void)
{
   return "Delete";
}

static int
delete_backup_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   bool force = false;
   int backup_index = -1;
   char* label = NULL;
   char* d = NULL;
   int number_of_backups = 0;
   struct backup** backups = NULL;
   struct backup* child = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   force = (bool)pgmoneta_art_search(nodes, NODE_FORCE);

   pgmoneta_log_debug("Delete (execute): %s/%s", config->common.servers[server].name, label);

   d = pgmoneta_get_server_backup(server);
   if (pgmoneta_load_infos(d, &number_of_backups, &backups))
   {
      pgmoneta_art_insert(nodes, NODE_ERROR_CODE, (uintptr_t)MANAGEMENT_ERROR_DELETE_BACKUP_NOBACKUPS, ValueInt32);
      goto error;
   }

   free(d);
   d = NULL;

   /* Find backup index */
   for (int i = 0; backup_index == -1 && i < number_of_backups; i++)
   {
      if (pgmoneta_compare_string(backups[i]->label, label))
      {
         backup_index = i;
      }
   }

   if (backup_index == -1)
   {
      pgmoneta_art_insert(nodes, NODE_ERROR_CODE, (uintptr_t)MANAGEMENT_ERROR_DELETE_BACKUP_NOBACKUP, ValueInt32);
      pgmoneta_log_error("Delete: No identifier for %s/%s", config->common.servers[server].name, label);
      goto error;
   }

   if (!force && backups[backup_index]->keep)
   {
      pgmoneta_art_insert(nodes, NODE_ERROR_CODE, (uintptr_t)MANAGEMENT_ERROR_DELETE_BACKUP_RETAINED, ValueInt32);
      pgmoneta_log_warn("Delete: Backup is retained for %s/%s", config->common.servers[server].name, label);
      goto error;
   }

   pgmoneta_get_backup_child(server, backups[backup_index], &child);
   if (child != NULL)
   {
      int ret = save_hashes(server, label, child->label);

      if (!ret)
      {
         ret = pgmoneta_rollup_backups(server, child->label, label);

         /* also after a failure, as the child may already be replaced */
         if (move_hashes(server, label, child->label))
         {
            ret = 1;
         }
      }

      if (ret)
      {
         pgmoneta_art_insert(nodes, NODE_ERROR_CODE, (uintptr_t)MANAGEMENT_ERROR_DELETE_BACKUP_ROLLUP, ValueInt32);
         pgmoneta_log_error("Delete: Unable to roll up backup %s to %s", label, child->label);
         goto error;
      }
   }

   if (delete_backup(server, backup_index, backups[backup_index], number_of_backups, backups, nodes))
   {
      pgmoneta_art_insert(nodes, NODE_ERROR_CODE, (uintptr_t)MANAGEMENT_ERROR_DELETE_BACKUP_FULL, ValueInt32);
      pgmoneta_log_error("Delete: Full backup error for %s/%s", config->common.servers[server].name, label);
      goto error;
   }

   pgmoneta_log_debug("Delete: %s/%s", config->common.servers[server].name, backups[backup_index]->label);

   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   if (config->common.servers[server].number_of_hot_standbys > 0)
   {
      d = pgmoneta_get_server_backup(server);

      if (pgmoneta_load_infos(d, &number_of_backups, &backups))
      {
         goto error;
      }

      if (number_of_backups == 0)
      {
         for (int j = 0; j < config->common.servers[server].number_of_hot_standbys; j++)
         {
            char* hs = NULL;
            hs = pgmoneta_append(hs, config->common.servers[server].hot_standby[j]);
            if (!pgmoneta_ends_with(hs, "/"))
            {
               hs = pgmoneta_append_char(hs, '/');
            }
            if (pgmoneta_exists(hs))
            {
               pgmoneta_delete_directory(hs);

               pgmoneta_log_info("Hot standby deleted: %s (directory %d: %s)",
                                 config->common.servers[server].name,
                                 j + 1,
                                 config->common.servers[server].hot_standby[j]);
            }
            free(hs);
         }
      }

      for (int i = 0; i < number_of_backups; i++)
      {
         free(backups[i]);
      }
      free(backups);
   }

   free(d);

   free(child);

   pgmoneta_log_trace("Delete is ready for %s", config->common.servers[server].name);

   return 0;

error:
   for (int i = 0; i < number_of_backups; i++)
   {
      free(backups[i]);
   }
   free(backups);

   free(d);

   free(child);

   pgmoneta_log_trace("Delete is ready for %s", config->common.servers[server].name);

   return 1;
}

static int
delete_backup(int server, int index, struct backup* backup __attribute__((unused)), int number_of_backups, struct backup** backups, struct art* nodes)
{
   int prev_index = -1;
   int next_index = -1;
   char* from = NULL;
   char* to = NULL;
   char* d = NULL;
   char* backup_dir = NULL;
   unsigned long size;
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct main_configuration* config;
   struct backup* temp_backup = NULL;

   config = (struct main_configuration*)shmem;

   /* Find previous valid backup */
   for (int i = index - 1; prev_index == -1 && i >= 0; i--)
   {
      if (pgmoneta_is_backup_struct_valid(server, backups[i]))
      {
         prev_index = i;
      }
   }

   /* Find next valid backup */
   for (int i = index + 1; next_index == -1 && i < number_of_backups; i++)
   {
      if (pgmoneta_is_backup_struct_valid(server, backups[i]))
      {
         next_index = i;
      }
   }

   if (prev_index != -1)
   {
      pgmoneta_log_trace("Prev label: %s/%s", config->common.servers[server].name, backups[prev_index]->label);
   }

   pgmoneta_log_trace("Delt label: %s/%s", config->common.servers[server].name, backups[index]->label);

   if (next_index != -1)
   {
      pgmoneta_log_trace("Next label: %s/%s", config->common.servers[server].name, backups[next_index]->label);
   }

   d = pgmoneta_get_server_backup_identifier(server, backups[index]->label);

   if (pgmoneta_is_backup_struct_valid(server, backups[index]) && next_index != -1)
   {
      number_of_workers = pgmoneta_get_number_of_workers(server);
      if (number_of_workers > 0 && pgmoneta_workers_initialize(number_of_workers, &workers))
      {
         pgmoneta_log_warn("Delete: failed to initialize %d workers, running sequentially", number_of_workers);
         workers = NULL;
      }

      from = pgmoneta_get_server_backup_identifier_data(server, backups[index]->label);
      to = pgmoneta_get_server_backup_identifier_data(server, backups[next_index]->label);
      if (relink_and_wait(from, to, &workers, nodes))
      {
         goto error;
      }
      if (relink_newer_backups(server, backups, number_of_backups, index, next_index))
      {
         goto error;
      }
   }

   if ((config->storage_engine & (STORAGE_ENGINE_S3 | STORAGE_ENGINE_AZURE | STORAGE_ENGINE_GCS)) &&
       pgmoneta_storage_remote_cleanup(server, backups[index]->label))
   {
      goto error;
   }
   if (pgmoneta_delete_directory(d))
   {
      goto error;
   }

   if (to != NULL)
   {
      free(d);
      d = pgmoneta_get_server_backup(server);
      backup_dir = pgmoneta_append(backup_dir, d);
      backup_dir = pgmoneta_append(backup_dir, backups[next_index]->label);
      size = pgmoneta_directory_size(backup_dir);
      if (pgmoneta_load_info(d, backups[next_index]->label, &temp_backup))
      {
         pgmoneta_log_error("Unable to get backup for directory %s", d);
         goto error;
      }
      temp_backup->backup_size = size;
      if (pgmoneta_save_info(d, temp_backup))
      {
         pgmoneta_log_error("Unable to save backup info for directory %s", d);
         goto error;
      }
   }

   free(temp_backup);
   free(backup_dir);
   free(d);
   free(from);
   free(to);

   return 0;

error:
   if (workers != NULL)
   {
      pgmoneta_workers_wait(workers);
      pgmoneta_workers_destroy(workers);
      workers = NULL;
   }

   free(temp_backup);
   free(backup_dir);
   free(d);
   free(from);
   free(to);
   return 1;
}

static int
relink_and_wait(char* from, char* to, struct workers** workers, struct art* nodes)
{
   if (!pgmoneta_is_storage_engine_enabled(STORAGE_ENGINE_LOCAL) &&
       (!pgmoneta_exists(from) || !pgmoneta_exists(to)))
   {
      pgmoneta_workers_destroy(*workers);
      *workers = NULL;
      return 0;
   }

   if (pgmoneta_relink(from, to, *workers))
   {
      pgmoneta_log_error("Delete: unable to relink files from %s to %s", from, to);
      return 1;
   }

   pgmoneta_workers_wait(*workers);
   if (*workers != NULL && !pgmoneta_workers_outcome_ok(*workers))
   {
      pgmoneta_workers_transfer_failures(*workers, nodes);
      return 1;
   }
   pgmoneta_workers_destroy(*workers);
   *workers = NULL;

   return 0;
}

static int
relink_newer_backups(int server, struct backup** backups, int number_of_backups, int index, int next_index)
{
   char* deleted = NULL;
   char* next = NULL;
   char* newer = NULL;
   int ret = 0;

   deleted = pgmoneta_get_server_backup_identifier(server, backups[index]->label);
   next = pgmoneta_get_server_backup_identifier(server, backups[next_index]->label);

   for (int i = index + 1; i < number_of_backups; i++)
   {
      if (i == next_index)
      {
         continue;
      }

      newer = pgmoneta_get_server_backup_identifier(server, backups[i]->label);
      if (pgmoneta_relink_newer(deleted, next, newer))
      {
         pgmoneta_log_warn("Delete: unable to repoint links in %s", newer);
      }
      free(newer);
      newer = NULL;
   }

   free(deleted);
   free(next);

   /* A backup with a backup.sha512.old was rolled up, so its files have new hashes */
   for (int i = index + 1; i < number_of_backups; i++)
   {
      char* rolled = pgmoneta_get_server_backup_identifier(server, backups[i]->label);
      char* old = pgmoneta_append(pgmoneta_append(NULL, rolled), "backup.sha512.old");

      if (pgmoneta_exists(old))
      {
         bool updated = true;

         for (int j = i + 1; j < number_of_backups; j++)
         {
            newer = pgmoneta_get_server_backup_identifier(server, backups[j]->label);
            if (pgmoneta_update_linked_sha512(newer, rolled))
            {
               pgmoneta_log_error("Delete: unable to update backup.sha512 in %s", newer);
               updated = false;
               ret = 1;
            }
            free(newer);
            newer = NULL;
         }

         if (updated)
         {
            pgmoneta_delete_file(old, NULL);
         }
      }

      free(old);
      free(rolled);
   }

   return ret;
}

/* Keep the hashes of the child before the roll up writes its files again, but only if the files
 * match them. Damage would get a correct hash in the roll up, and can't be found after it */
static int
save_hashes(int server, char* label, char* child)
{
   char* from = NULL;
   char* to = NULL;
   int ret = 0;
   struct main_configuration* config = (struct main_configuration*)shmem;

   from = pgmoneta_append(pgmoneta_get_server_backup_identifier(server, child), "backup.sha512");
   to = pgmoneta_append(pgmoneta_get_server_backup_identifier(server, label), "backup.sha512.old");

   /* left by a delete that failed */
   if (pgmoneta_exists(to))
   {
      pgmoneta_delete_file(to, NULL);
   }

   if (pgmoneta_exists(to))
   {
      ret = 1;
   }
   else
   {
      switch (pgmoneta_verify_sha512(server, child, !pgmoneta_is_storage_engine_enabled(STORAGE_ENGINE_LOCAL), NULL))
      {
         case 0:
            ret = pgmoneta_copy_file(from, to, NULL);
            break;
         case 1:
            pgmoneta_log_warn("Delete: %s/%s is damaged, newer backups keep their hashes",
                              config->common.servers[server].name, child);
            break;
         default:
            break;
      }
   }

   free(from);
   free(to);

   return ret;
}

/* The saved hashes belong to the files of the child, so they are kept with them. If the delete
 * fails later, the next one can still update the newer backups */
static int
move_hashes(int server, char* label, char* child)
{
   char* from = NULL;
   char* to = NULL;
   int ret = 0;

   from = pgmoneta_append(pgmoneta_get_server_backup_identifier(server, label), "backup.sha512.old");
   to = pgmoneta_append(pgmoneta_get_server_backup_identifier(server, child), "backup.sha512.old");

   if (pgmoneta_exists(from))
   {
      ret = pgmoneta_move_file(from, to);
   }

   free(from);
   free(to);

   return ret;
}
