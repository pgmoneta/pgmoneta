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
#include <compression.h>
#include <hot_standby.h>
#include <info.h>
#include <job.h>
#include <logging.h>
#include <management.h>
#include <progress.h>
#include <storage.h>
#include <utils.h>
#include <value.h>
#include <workflow.h>
#include <workflow_funcs.h>

/* system */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define SETUP    0
#define EXECUTE  1
#define TEARDOWN 2

static struct workflow* wf_backup(void);
static struct workflow* wf_incremental_backup(void);
static struct workflow* wf_restore(struct backup* backup);
static struct workflow* wf_combine(bool combine_as_is);
static struct workflow* wf_verify(struct backup* backup);
static struct workflow* wf_archive(struct backup* backup);
static struct workflow* wf_delete_backup(void);
static struct workflow* wf_retention(void);
static struct workflow* wf_post_rollup(struct backup* backup);
static struct workflow* wf_list_s3_objects(void);
static struct workflow* wf_list_azure_objects(void);

static int get_error_code(int type, int flow, struct art* nodes);

struct workflow*
pgmoneta_workflow_create(int workflow_type, struct backup* backup)
{
   struct workflow* w = NULL;
   struct workflow* c = NULL;

   switch (workflow_type)
   {
      case WORKFLOW_TYPE_BACKUP:
         w = wf_backup();
         break;
      case WORKFLOW_TYPE_RESTORE:
         w = wf_restore(backup);
         break;
      case WORKFLOW_TYPE_COMBINE:
         w = wf_combine(false);
         break;
      case WORKFLOW_TYPE_COMBINE_AS_IS:
         w = wf_combine(true);
         break;
      case WORKFLOW_TYPE_POST_ROLLUP:
         w = wf_post_rollup(backup);
         break;
      case WORKFLOW_TYPE_VERIFY:
         w = wf_verify(backup);
         break;
      case WORKFLOW_TYPE_ARCHIVE:
         w = wf_archive(backup);
         break;
      case WORKFLOW_TYPE_DELETE_BACKUP:
         w = wf_delete_backup();
         break;
      case WORKFLOW_TYPE_S3_LIST:
         w = wf_list_s3_objects();
         break;
      case WORKFLOW_TYPE_AZURE_LIST:
         w = wf_list_azure_objects();
         break;
      case WORKFLOW_TYPE_RETENTION:
         w = wf_retention();
         break;
      case WORKFLOW_TYPE_INCREMENTAL_BACKUP:
         w = wf_incremental_backup();
         break;
      default:
         break;
   }

   if (w != NULL)
   {
      c = w;
      while (c != NULL)
      {
         c->type = workflow_type;
         c = c->next;
      }
   }

   return w;
}

int
pgmoneta_phase_from_workflow_name(char* name)
{
   if (pgmoneta_compare_string(name, PHASE_NAME_BASEBACKUP) || pgmoneta_compare_string(name, PHASE_NAME_INCREMENTAL_BACKUP))
   {
      return PHASE_BASEBACKUP;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_MANIFEST))
   {
      return PHASE_MANIFEST;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_SHA512))
   {
      return PHASE_SHA512;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_LINK))
   {
      return PHASE_LINKING;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_ZSTD) || pgmoneta_compare_string(name, PHASE_NAME_GZIP) || pgmoneta_compare_string(name, PHASE_NAME_LZ4) || pgmoneta_compare_string(name, PHASE_NAME_BZIP2))
   {
      return PHASE_COMPRESSION;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_ENCRYPTION))
   {
      return PHASE_ENCRYPTION;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_DELETE))
   {
      return PHASE_DELETE;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_INFO))
   {
      return PHASE_INFO;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_RESTORE))
   {
      return PHASE_RESTORE;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_VERIFY))
   {
      return PHASE_VERIFY;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_COPY_WAL))
   {
      return PHASE_COPY_WAL;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_RECOVERY_INFO))
   {
      return PHASE_RECOVERY_INFO;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_EXCLUDED_FILES))
   {
      return PHASE_EXCLUDED_FILES;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_PERMISSIONS))
   {
      return PHASE_PERMISSIONS;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_CLEANUP))
   {
      return PHASE_CLEANUP;
   }
   if (pgmoneta_compare_string(name, PHASE_NAME_COMBINE_INCREMENTAL))
   {
      return PHASE_COMBINE_INCREMENTAL;
   }
   return -1;
}

int
pgmoneta_workflow_nodes(int server, char* identifier, struct art* nodes, struct backup** backup)
{
   char* server_base = NULL;
   char* server_backup = NULL;
   char* backup_dir = NULL;
   char* backup_base = NULL;
   char* backup_data = NULL;
   struct backup* bck = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   *backup = NULL;

   if (!pgmoneta_art_contains_key(nodes, USER_SERVER))
   {
      if (pgmoneta_art_insert(nodes, USER_SERVER, (uintptr_t)config->common.servers[server].name, ValueString))
      {
         goto error;
      }
   }

   if (!pgmoneta_art_contains_key(nodes, NODE_SERVER_ID))
   {
      if (pgmoneta_art_insert(nodes, NODE_SERVER_ID, (uintptr_t)server, ValueInt32))
      {
         goto error;
      }
   }

   if (!pgmoneta_art_contains_key(nodes, USER_IDENTIFIER))
   {
      if (pgmoneta_art_insert(nodes, USER_IDENTIFIER, (uintptr_t)identifier, ValueString))
      {
         goto error;
      }
   }

   if (!pgmoneta_art_contains_key(nodes, NODE_SERVER_BASE))
   {
      server_base = pgmoneta_append(server_base, config->base_dir);
      if (!pgmoneta_ends_with(server_base, "/"))
      {
         server_base = pgmoneta_append(server_base, "/");
      }
      server_base = pgmoneta_append(server_base, config->common.servers[server].name);
      if (!pgmoneta_ends_with(server_base, "/"))
      {
         server_base = pgmoneta_append(server_base, "/");
      }

      if (pgmoneta_art_insert(nodes, NODE_SERVER_BASE, (uintptr_t)server_base, ValueString))
      {
         free(server_base);
         goto error;
      }

      free(server_base);
      server_base = NULL;
   }

   if (!pgmoneta_art_contains_key(nodes, NODE_SERVER_BACKUP))
   {
      server_backup = pgmoneta_append(server_backup, (char*)pgmoneta_art_search(nodes, NODE_SERVER_BASE));
      server_backup = pgmoneta_append(server_backup, "backup/");

      if (pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)server_backup, ValueString))
      {
         free(server_backup);
         goto error;
      }

      free(server_backup);
      server_backup = NULL;
   }

   if (identifier != NULL)
   {
      backup_dir = pgmoneta_append(backup_dir, (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP));

      if (pgmoneta_load_info(backup_dir, identifier, &bck))
      {
         pgmoneta_log_error("pgmoneta_workflow_nodes: Unable to get backup for %s", identifier);
         goto error;
      }

      if (strlen(bck->label) > 0)
      {
         if (!pgmoneta_art_contains_key(nodes, NODE_LABEL))
         {
            if (pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)bck->label, ValueString))
            {
               goto error;
            }
         }
      }
      else
      {
         if (!pgmoneta_art_contains_key(nodes, NODE_LABEL))
         {
            if (pgmoneta_art_insert(nodes, NODE_LABEL, (uintptr_t)identifier, ValueString))
            {
               goto error;
            }
         }
      }

      if (!pgmoneta_art_contains_key(nodes, NODE_BACKUP))
      {
         if (pgmoneta_art_insert(nodes, NODE_BACKUP, (uintptr_t)bck, ValueMem))
         {
            pgmoneta_log_error("pgmoneta_workflow_nodes: Unable to insert backup for %s", identifier);
            goto error;
         }
      }

      backup_base = NULL;
      backup_base = pgmoneta_append(backup_base, (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP));
      if (strlen(bck->label) > 0)
      {
         backup_base = pgmoneta_append(backup_base, bck->label);
      }
      else
      {
         backup_base = pgmoneta_append(backup_base, identifier);
      }
      if (!pgmoneta_ends_with(backup_base, "/"))
      {
         backup_base = pgmoneta_append(backup_base, "/");
      }

      if (!pgmoneta_art_contains_key(nodes, NODE_BACKUP_BASE))
      {
         if (pgmoneta_art_insert(nodes, NODE_BACKUP_BASE, (uintptr_t)backup_base, ValueString))
         {
            pgmoneta_log_error("pgmoneta_workflow_nodes: Unable to insert backup base for %s", identifier);
            goto error;
         }
      }

      backup_data = pgmoneta_append(backup_data, backup_base);
      backup_data = pgmoneta_append(backup_data, "data/");

      if (!pgmoneta_art_contains_key(nodes, NODE_BACKUP_DATA))
      {
         if (pgmoneta_art_insert(nodes, NODE_BACKUP_DATA, (uintptr_t)backup_data, ValueString))
         {
            pgmoneta_log_error("pgmoneta_workflow_nodes: Unable to insert backup data for %s", identifier);
            goto error;
         }
      }

      free(backup_dir);
      free(backup_base);
      free(backup_data);

      backup_dir = NULL;
      backup_base = NULL;
      backup_data = NULL;
   }
   else
   {
      bck = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);
   }
   *backup = bck;

   return 0;

error:

   free(backup_dir);
   free(backup_base);
   free(backup_data);
   free(bck);
   return 1;
}

int
pgmoneta_workflow_execute(struct workflow* workflow, struct art* nodes,
                          char** error_name, int* error_code)
{
   char* en = NULL;
   int ec = -1;
   int server = -1;
   bool progress_enabled = false;
   struct workflow* current = NULL;
   struct main_configuration* config = (struct main_configuration*)shmem;
   bool async_job = false;

   *error_name = en;
   *error_code = ec;

   if (pgmoneta_art_contains_key(nodes, NODE_SERVER_ID))
   {
      server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
      progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));
   }

   async_job = pgmoneta_job_is_active(server);

   current = workflow;
   while (current != NULL)
   {
      if (current->setup(current->name(), nodes))
      {
         en = current->name();
         ec = get_error_code(current->type, SETUP, nodes);
         goto error;
      }
      current = current->next;
   }

   current = workflow;
   while (current != NULL)
   {
      int phase = pgmoneta_phase_from_workflow_name(current->name());
      if (progress_enabled)
      {
         if (phase > 0)
         {
            char* key = pgmoneta_progress_limit_node_key(phase);
            if (key != NULL && pgmoneta_art_contains_key(nodes, key))
            {
               pgmoneta_progress_next_phase(server, phase, nodes);
            }
         }
      }

      if (async_job && phase != -1)
      {
         pgmoneta_job_update_phase(server, phase);
      }

      if (current->execute(current->name(), nodes))
      {
         en = current->name();
         ec = get_error_code(current->type, EXECUTE, nodes);
         goto error;
      }

      if (progress_enabled)
      {
         if (phase > 0)
         {
            char* key = pgmoneta_progress_limit_node_key(phase);
            if (key != NULL && pgmoneta_art_contains_key(nodes, key))
            {
               int limit = (int)(uintptr_t)pgmoneta_art_search(nodes, key);
               atomic_store(&config->common.servers[server].progress.percentage, limit);
               atomic_store(&config->common.servers[server].progress.current_phase, phase);
            }
         }
      }

      current = current->next;
   }

   if (progress_enabled)
   {
      atomic_store(&config->common.servers[server].progress.percentage, 100);
      atomic_store(&config->common.servers[server].progress.current_phase, PHASE_NONE);
   }

   current = workflow;
   while (current != NULL)
   {
      if (current->teardown(current->name(), nodes))
      {
         en = current->name();
         ec = get_error_code(current->type, TEARDOWN, nodes);
         goto error;
      }
      current = current->next;
   }

   return 0;

error:

   *error_name = en;
   *error_code = ec;

   return 1;
}

int
pgmoneta_workflow_destroy(struct workflow* workflow)
{
   struct workflow* wf = NULL;
   struct workflow* nxt = NULL;

   if (workflow != NULL)
   {
      wf = workflow;

      while (wf != NULL)
      {
         nxt = wf->next;

         free(wf);

         wf = nxt;
      }
   }

   return 0;
}

int
pgmoneta_common_setup(char* name, struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, USER_IDENTIFIER));
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("%s (setup): %s/%s", name, config->common.servers[server].name, label);

   return 0;
}

int
pgmoneta_common_teardown(char* name, struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, USER_IDENTIFIER));
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("%s (teardown): %s/%s", name, config->common.servers[server].name, label);

   return 0;
}

const char*
pgmoneta_phase_name(int phase)
{
   switch (phase)
   {
      case PHASE_BASEBACKUP:
         return PHASE_NAME_BASEBACKUP;
      case PHASE_MANIFEST:
         return PHASE_NAME_MANIFEST;
      case PHASE_SHA512:
         return PHASE_NAME_SHA512;
      case PHASE_LINKING:
         return PHASE_NAME_LINKING;
      case PHASE_COMPRESSION:
         return PHASE_NAME_COMPRESSION;
      case PHASE_ENCRYPTION:
         return PHASE_NAME_ENCRYPTION;
      case PHASE_INFO:
         return PHASE_NAME_INFO;
      case PHASE_RESTORE:
         return PHASE_NAME_RESTORE;
      case PHASE_VERIFY:
         return PHASE_NAME_VERIFY;
      case PHASE_DELETE:
         return PHASE_NAME_DELETE;
      case PHASE_COPY_WAL:
         return PHASE_NAME_COPY_WAL;
      case PHASE_RECOVERY_INFO:
         return PHASE_NAME_RECOVERY_INFO;
      case PHASE_EXCLUDED_FILES:
         return PHASE_NAME_EXCLUDED_FILES;
      case PHASE_PERMISSIONS:
         return PHASE_NAME_PERMISSIONS;
      case PHASE_COMBINE_INCREMENTAL:
         return PHASE_NAME_COMBINE_INCREMENTAL;
      case PHASE_CLEANUP:
         return PHASE_NAME_CLEANUP;
      default:
         return PHASE_NAME_UNKNOWN;
   }
}

const char*
pgmoneta_workflow_name(int workflow_type)
{
   switch (workflow_type)
   {
      case WORKFLOW_TYPE_BACKUP:
         return WORKFLOW_NAME_BACKUP;
      case WORKFLOW_TYPE_INCREMENTAL_BACKUP:
         return WORKFLOW_NAME_INCREMENTAL_BACKUP;
      case WORKFLOW_TYPE_RESTORE:
         return WORKFLOW_NAME_RESTORE;
      case WORKFLOW_TYPE_ARCHIVE:
         return WORKFLOW_NAME_ARCHIVE;
      case WORKFLOW_TYPE_DELETE_BACKUP:
         return WORKFLOW_NAME_DELETE_BACKUP;
      case WORKFLOW_TYPE_RETENTION:
         return WORKFLOW_NAME_RETENTION;
      case WORKFLOW_TYPE_VERIFY:
         return WORKFLOW_NAME_VERIFY;
      case WORKFLOW_TYPE_COMBINE:
         return WORKFLOW_NAME_COMBINE;
      case WORKFLOW_TYPE_COMBINE_AS_IS:
         return WORKFLOW_NAME_COMBINE_AS_IS;
      case WORKFLOW_TYPE_POST_ROLLUP:
         return WORKFLOW_NAME_POST_ROLLUP;
      case WORKFLOW_TYPE_S3_LIST:
         return WORKFLOW_NAME_S3_LIST;
      case WORKFLOW_TYPE_AZURE_LIST:
         return WORKFLOW_NAME_AZURE_LIST;
      default:
         return WORKFLOW_NAME_UNKNOWN;
   }
}

static struct workflow*
wf_backup(void)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;

   head = pgmoneta_create_basebackup();
   current = head;

   current->next = pgmoneta_create_configuration();
   current = current->next;

   current->next = pgmoneta_create_manifest();
   current = current->next;

   current->next = pgmoneta_create_extra();
   current = current->next;

   current->next = pgmoneta_storage_create_local();
   current = current->next;

   current->next = pgmoneta_create_hot_standby();
   current = current->next;

#ifdef DEBUG
   if (config->link)
   {
      current->next = pgmoneta_create_link();
      current = current->next;
   }
#else
   current->next = pgmoneta_create_link();
   current = current->next;
#endif

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_BACKUP);
   current = current->next;

   if (config->storage_engine & STORAGE_ENGINE_SSH)
   {
      current->next = pgmoneta_create_sha256();
      current = current->next;
   }

   current->next = pgmoneta_create_sha512();
   current = current->next;

   if ((config->storage_engine & STORAGE_ENGINE_SSH) ||
       (config->storage_engine & STORAGE_ENGINE_S3) ||
       (config->storage_engine & STORAGE_ENGINE_AZURE) ||
       (config->storage_engine & STORAGE_ENGINE_GCS))
   {
      current->next = pgmoneta_storage_create_remote();
      current = current->next;
   }

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_restore(struct backup* backup)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;

   if (backup == NULL)
   {
      return NULL;
   }

   head = pgmoneta_create_restore();
   current = head;

   if (backup->encryption != ENCRYPTION_NONE)
   {
      current->next = pgmoneta_encryption(false);
      current = current->next;
   }

   switch (COMPRESSION_ALGORITHM(backup->compression))
   {
      case COMPRESSION_ALG_GZIP:
         current->next = pgmoneta_create_gzip(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_ZSTD:
         current->next = pgmoneta_create_zstd(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_LZ4:
         current->next = pgmoneta_create_lz4(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_BZIP2:
         current->next = pgmoneta_create_bzip2(false);
         current = current->next;
         break;
   }

   current->next = pgmoneta_create_copy_wal();
   current = current->next;

   /* recovery info edits postgresql.conf, so the held-back files must be in place first */
   current->next = pgmoneta_restore_excluded_files();
   current = current->next;

   current->next = pgmoneta_create_recovery_info();
   current = current->next;

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_RESTORE);
   current = current->next;

   current->next = pgmoneta_create_cleanup(CLEANUP_TYPE_RESTORE);
   current = current->next;

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_combine(bool combine_as_is)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;

   head = pgmoneta_create_combine_incremental();
   current = head;

   if (!combine_as_is)
   {
      current->next = pgmoneta_create_copy_wal();
      current = current->next;

      current->next = pgmoneta_create_recovery_info();
      current = current->next;

      current->next = pgmoneta_create_permissions(PERMISSION_TYPE_RESTORE);
      current = current->next;

      current->next = pgmoneta_create_cleanup(CLEANUP_TYPE_RESTORE);
      current = current->next;
   }

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_post_rollup(struct backup* backup)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;
   struct main_configuration* config = NULL;

   if (backup == NULL)
   {
      return NULL;
   }

   config = (struct main_configuration*)shmem;

   head = pgmoneta_create_manifest();
   current = head;

   current->next = pgmoneta_create_extra();
   current = current->next;

   current->next = pgmoneta_storage_create_local();
   current = current->next;

   switch (COMPRESSION_ALGORITHM(backup->compression))
   {
      case COMPRESSION_ALG_GZIP:
         current->next = pgmoneta_create_gzip(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_ZSTD:
         current->next = pgmoneta_create_zstd(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_LZ4:
         current->next = pgmoneta_create_lz4(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_BZIP2:
         current->next = pgmoneta_create_bzip2(true);
         current = current->next;
         break;
   }

   if (backup->encryption != ENCRYPTION_NONE)
   {
      current->next = pgmoneta_encryption(true);
      current = current->next;
   }

#ifdef DEBUG
   if (config->link)
   {
      current->next = pgmoneta_create_link();
      current = current->next;
   }
#else
   current->next = pgmoneta_create_link();
   current = current->next;
#endif

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_BACKUP);
   current = current->next;

   if (config->storage_engine & STORAGE_ENGINE_SSH)
   {
      current->next = pgmoneta_create_sha256();
      current = current->next;
   }

   current->next = pgmoneta_create_sha512();
   current = current->next;

   if ((config->storage_engine & STORAGE_ENGINE_S3) ||
       (config->storage_engine & STORAGE_ENGINE_AZURE) ||
       (config->storage_engine & STORAGE_ENGINE_GCS))
   {
      current->next = pgmoneta_storage_create_remote_delete();
      current = current->next;
   }

   if ((config->storage_engine & STORAGE_ENGINE_SSH) ||
       (config->storage_engine & STORAGE_ENGINE_S3) ||
       (config->storage_engine & STORAGE_ENGINE_AZURE) ||
       (config->storage_engine & STORAGE_ENGINE_GCS))
   {
      current->next = pgmoneta_storage_create_remote();
      current = current->next;
   }

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif
   return head;
}

static struct workflow*
wf_incremental_backup(void)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;

   head = pgmoneta_create_incremental_backup();
   current = head;

   current->next = pgmoneta_create_configuration();
   current = current->next;

   current->next = pgmoneta_create_manifest();
   current = current->next;

   current->next = pgmoneta_create_extra();
   current = current->next;

   current->next = pgmoneta_storage_create_local();
   current = current->next;

   current->next = pgmoneta_create_hot_standby();
   current = current->next;

   switch (COMPRESSION_ALGORITHM(config->compression_type))
   {
      case COMPRESSION_ALG_GZIP:
         current->next = pgmoneta_create_gzip(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_ZSTD:
         current->next = pgmoneta_create_zstd(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_LZ4:
         current->next = pgmoneta_create_lz4(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_BZIP2:
         current->next = pgmoneta_create_bzip2(true);
         current = current->next;
         break;
   }

   if (config->common.encryption != ENCRYPTION_NONE)
   {
      current->next = pgmoneta_encryption(true);
      current = current->next;
   }

   current->next = pgmoneta_create_link();
   current = current->next;

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_BACKUP);
   current = current->next;

   if (config->storage_engine & STORAGE_ENGINE_SSH)
   {
      current->next = pgmoneta_create_sha256();
      current = current->next;
   }

   current->next = pgmoneta_create_sha512();
   current = current->next;

   if ((config->storage_engine & STORAGE_ENGINE_SSH) ||
       (config->storage_engine & STORAGE_ENGINE_S3) ||
       (config->storage_engine & STORAGE_ENGINE_AZURE) ||
       (config->storage_engine & STORAGE_ENGINE_GCS))
   {
      current->next = pgmoneta_storage_create_remote();
      current = current->next;
   }

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_verify(struct backup* backup)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;

   if (backup == NULL)
   {
      return NULL;
   }

   head = pgmoneta_create_restore();
   current = head;

   if (backup->encryption != ENCRYPTION_NONE)
   {
      current->next = pgmoneta_encryption(false);
      current = current->next;
   }

   switch (COMPRESSION_ALGORITHM(backup->compression))
   {
      case COMPRESSION_ALG_GZIP:
         current->next = pgmoneta_create_gzip(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_ZSTD:
         current->next = pgmoneta_create_zstd(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_LZ4:
         current->next = pgmoneta_create_lz4(false);
         current = current->next;
         break;
      case COMPRESSION_ALG_BZIP2:
         current->next = pgmoneta_create_bzip2(false);
         current = current->next;
         break;
   }

   current->next = pgmoneta_restore_excluded_files();
   current = current->next;

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_RESTORE);
   current = current->next;

   current->next = pgmoneta_create_verify();
   current = current->next;

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_archive(struct backup* backup)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;

   if (backup == NULL)
   {
      return NULL;
   }

   head = pgmoneta_create_archive();
   current = head;

   switch (COMPRESSION_ALGORITHM(backup->compression))
   {
      case COMPRESSION_ALG_GZIP:
         current->next = pgmoneta_create_gzip(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_ZSTD:
         current->next = pgmoneta_create_zstd(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_LZ4:
         current->next = pgmoneta_create_lz4(true);
         current = current->next;
         break;
      case COMPRESSION_ALG_BZIP2:
         current->next = pgmoneta_create_bzip2(true);
         current = current->next;
         break;
   }

   if (backup->encryption != ENCRYPTION_NONE)
   {
      current->next = pgmoneta_encryption(true);
      current = current->next;
   }

   current->next = pgmoneta_create_permissions(PERMISSION_TYPE_ARCHIVE);
   current = current->next;

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_retention(void)
{
   struct workflow* head = NULL;

   head = pgmoneta_create_retention();

#ifdef DEBUG
   struct workflow* current = NULL;
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_delete_backup(void)
{
   struct workflow* head = NULL;
   struct workflow* current = NULL;
   struct main_configuration* config = NULL;

   head = pgmoneta_create_delete_backup();
   current = head;

   config = (struct main_configuration*)shmem;

   if ((config->storage_engine & STORAGE_ENGINE_S3) ||
       (config->storage_engine & STORAGE_ENGINE_AZURE) ||
       (config->storage_engine & STORAGE_ENGINE_GCS))
   {
      current->next = pgmoneta_storage_create_remote_delete();
      current = current->next;
   }

#ifdef DEBUG
   current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_list_s3_objects(void)
{
   struct workflow* head = NULL;
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;

   if (config->storage_engine & STORAGE_ENGINE_S3)
   {
      head = pgmoneta_storage_create_s3(WORKFLOW_TYPE_S3_LIST);
   }

#ifdef DEBUG
   struct workflow* current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static struct workflow*
wf_list_azure_objects(void)
{
   struct workflow* head = NULL;
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;

   if (config->storage_engine & STORAGE_ENGINE_AZURE)
   {
      head = pgmoneta_storage_create_azure(WORKFLOW_TYPE_AZURE_LIST);
   }

#ifdef DEBUG
   struct workflow* current = head;
   while (current != NULL)
   {
      assert(current->name != NULL);
      assert(current->setup != NULL);
      assert(current->execute != NULL);
      assert(current->teardown != NULL);
      current = current->next;
   }
#endif

   return head;
}

static int
get_error_code(int type, int flow, struct art* nodes)
{
   if (pgmoneta_art_contains_key(nodes, NODE_ERROR_CODE))
   {
      return (int)pgmoneta_art_search(nodes, NODE_ERROR_CODE);
   }

   if (type == WORKFLOW_TYPE_BACKUP)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_BACKUP_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_BACKUP_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_BACKUP_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_RESTORE)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_RESTORE_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_RESTORE_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_RESTORE_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_ARCHIVE)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_ARCHIVE_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_ARCHIVE_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_ARCHIVE_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_DELETE_BACKUP)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_DELETE_BACKUP_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_DELETE_BACKUP_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_DELETE_BACKUP_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_RETENTION)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_RETENTION_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_RETENTION_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_RETENTION_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_WAL_SHIPPING)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_WAL_SHIPPING_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_WAL_SHIPPING_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_WAL_SHIPPING_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_VERIFY)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_VERIFY_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_VERIFY_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_VERIFY_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_INCREMENTAL_BACKUP)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_INCREMENTAL_BACKUP_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_INCREMENTAL_BACKUP_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_INCREMENTAL_BACKUP_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_COMBINE)
   {
      if (flow == SETUP)
      {
         return MANAGEMENT_ERROR_COMBINE_SETUP;
      }
      else if (flow == EXECUTE)
      {
         return MANAGEMENT_ERROR_COMBINE_EXECUTE;
      }
      else if (flow == TEARDOWN)
      {
         return MANAGEMENT_ERROR_COMBINE_TEARDOWN;
      }
      else
      {
         pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
         return -1;
      }
   }
   else if (type == WORKFLOW_TYPE_S3_LIST)
   {
      return MANAGEMENT_ERROR_LIST_S3_ERROR;
   }
   else if (type == WORKFLOW_TYPE_AZURE_LIST)
   {
      return MANAGEMENT_ERROR_LIST_AZURE_ERROR;
   }
   else
   {
      pgmoneta_log_error("Incorrect error code: %d/%d", type, flow);
      return -1;
   }
}
