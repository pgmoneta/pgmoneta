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

/*
 * se_remote: fans a backup out to all configured remote storage backends,
 * driven by the engines[] capability table.
 */

/* pgmoneta */
#include <pgmoneta.h>
#include <deque.h>
#include <info.h>
#include <logging.h>
#include <shmem.h>
#include <storage.h>
#include <utils.h>
#include <workers.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Per-backend upload/cleanup entry points defined in their respective se_*.c
 * (pgmoneta_s3_cleanup lives in storage.h). */
extern int ssh_upload(int server, char* label, int compression, int encryption);
extern int s3_upload(int server, char* label, int compression, int encryption);
extern int s3_download(int server, char* label, char* local_root);
extern int s3_download_file(int server, char* label, char* relative_path, char* local_path);
extern int azure_upload(int server, char* label, int compression, int encryption);
extern int azure_cleanup(int server, char* label);
extern int azure_download(int server, char* label, char* local_root);
extern int azure_download_file(int server, char* label, char* relative_path, char* local_path);
extern int gcs_upload(int server, char* label, int compression, int encryption);
extern int gcs_cleanup(int server, char* label);
extern int gcs_download(int server, char* label, char* local_root);
extern int gcs_download_file(int server, char* label, char* relative_path, char* local_path);

/* The contract each remote backend must implement */
struct storage_engine
{
   const char* name;
   int engine_flag;
   int capabilities;
   int (*upload)(int server, char* label, int compression, int encryption);
   int (*cleanup)(int server, char* label);
   int (*download)(int server, char* label, char* local_root);
   int (*download_file)(int server, char* label, char* relative_path, char* local_path);
   int (*wal_ship)(int server, char* wal_dir, char* filename, bool partial);
   int (*wal_delete_partial)(int server, char* filename);
   int (*wal_delete_older_than)(int server, char* srv_wal);
};

static const struct storage_engine engines[] = {
   {"SSH", STORAGE_ENGINE_SSH,
    STORAGE_CAP_ATOMIC_RENAME,
    ssh_upload, NULL, NULL, NULL, NULL, NULL, NULL},
   {"S3", STORAGE_ENGINE_S3,
    STORAGE_CAP_RANGE_GET | STORAGE_CAP_BATCH_DELETE | STORAGE_CAP_MULTIPART | STORAGE_CAP_PARALLEL_SAFE,
    s3_upload, pgmoneta_s3_cleanup, s3_download, s3_download_file,
    pgmoneta_s3_wal_ship, pgmoneta_s3_wal_delete_partial, pgmoneta_s3_wal_delete_older_than},
   {"Azure", STORAGE_ENGINE_AZURE,
    STORAGE_CAP_RANGE_GET | STORAGE_CAP_PARALLEL_SAFE,
    azure_upload, azure_cleanup, azure_download, azure_download_file,
    pgmoneta_azure_wal_ship, pgmoneta_azure_wal_delete_partial, pgmoneta_azure_wal_delete_older_than},
   {"GCS", STORAGE_ENGINE_GCS,
    STORAGE_CAP_RANGE_GET | STORAGE_CAP_PARALLEL_SAFE,
    gcs_upload, gcs_cleanup, gcs_download, gcs_download_file, NULL, NULL, NULL},
};

#define N_ENGINES ((int)(sizeof(engines) / sizeof(engines[0])))

struct remote_task
{
   struct worker_common common;
   const struct storage_engine* engine;
   int server;
   char* label;
   int compression;
   int encryption;
   int result;
   double elapsed;
};

static char* remote_upload_name(void);
static int remote_upload_setup(char*, struct art*);
static int remote_upload_execute(char*, struct art*);
static int remote_upload_teardown(char*, struct art*);
static void maybe_delete_local_data(int server, char* label);

static char* remote_delete_name(void);
static int remote_delete_execute(char*, struct art*);
static int remote_noop(char*, struct art*);

static void
backend_task(struct worker_common* wc)
{
   struct remote_task* t = (struct remote_task*)wc;
   struct timespec start;
   struct timespec end;

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start);
#endif

   pgmoneta_log_debug("remote_upload: %s started", t->engine->name);

   t->result = t->engine->upload(t->server, t->label, t->compression, t->encryption);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end);
#endif

   t->elapsed = pgmoneta_compute_duration(start, end);

   pgmoneta_log_debug("remote_upload: %s finished (%.2fs)", t->engine->name, t->elapsed);
}

struct workflow*
pgmoneta_storage_create_remote(void)
{
   struct workflow* wf = malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &remote_upload_name;
   wf->setup = &remote_upload_setup;
   wf->execute = &remote_upload_execute;
   wf->teardown = &remote_upload_teardown;
   wf->next = NULL;

   return wf;
}

struct workflow*
pgmoneta_storage_create_remote_delete(void)
{
   struct workflow* wf = malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &remote_delete_name;
   wf->setup = &remote_noop;
   wf->execute = &remote_delete_execute;
   wf->teardown = &remote_noop;
   wf->next = NULL;

   return wf;
}

static int
create_staging_root(int server, char** root)
{
   char staging[MAX_PATH];
   char* ws = NULL;
   struct main_configuration* config = (struct main_configuration*)shmem;

   *root = NULL;

   ws = pgmoneta_get_server_workspace(server);
   if (ws == NULL)
   {
      pgmoneta_log_error("remote_download: no workspace for %s", config->common.servers[server].name);
      return 1;
   }

   pgmoneta_snprintf(staging, sizeof(staging), "%s.tmp_%s_XXXXXX", ws, config->common.servers[server].name);
   free(ws);

   if (mkdtemp(staging) == NULL)
   {
      pgmoneta_log_error("remote_download: could not create staging directory %s", staging);
      return 1;
   }

   *root = pgmoneta_append(pgmoneta_append(NULL, staging), "/");
   if (*root == NULL)
   {
      return 1;
   }

   return 0;
}

void
pgmoneta_storage_remote_unstage(struct art* nodes, char** staging)
{
   if (nodes != NULL)
   {
      pgmoneta_art_delete(nodes, NODE_STAGED_ROOT);
   }

   if (staging == NULL || *staging == NULL)
   {
      return;
   }

   pgmoneta_delete_directory(*staging);
   free(*staging);
   *staging = NULL;
}

int
pgmoneta_storage_remote_download_into(int server, int engine_flag, char* label, const char* staging_root)
{
   char* local_root = NULL;
   int rc;
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (label == NULL || staging_root == NULL)
   {
      return 1;
   }

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (engines[i].engine_flag != engine_flag)
      {
         continue;
      }

      if (!(config->storage_engine & engines[i].engine_flag))
      {
         pgmoneta_log_error("remote_download: %s storage engine is not configured for %s",
                            engines[i].name, config->common.servers[server].name);
         return 1;
      }

      if (engines[i].download == NULL)
      {
         pgmoneta_log_error("remote_download: %s storage engine does not support download for %s",
                            engines[i].name, config->common.servers[server].name);
         return 1;
      }

      local_root = pgmoneta_format_and_append(NULL, "%s%s/", staging_root, label);
      if (local_root == NULL)
      {
         return 1;
      }

      pgmoneta_log_debug("remote_download: staging %s/%s from %s into %s",
                         config->common.servers[server].name, label, engines[i].name, staging_root);

      rc = engines[i].download(server, label, local_root);

      free(local_root);
      return rc;
   }

   pgmoneta_log_error("remote_download: unknown storage engine %d for %s",
                      engine_flag, config->common.servers[server].name);

   return 1;
}

int
pgmoneta_storage_remote_download(int server, int engine_flag, char* label, char** root)
{
   if (root == NULL)
   {
      return 1;
   }

   *root = NULL;

   if (create_staging_root(server, root))
   {
      return 1;
   }

   return pgmoneta_storage_remote_download_into(server, engine_flag, label, *root);
}

int
pgmoneta_storage_remote_download_file(int server, char* label, char* relative_path, char* local_path)
{
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (label == NULL || relative_path == NULL || local_path == NULL)
   {
      return 1;
   }

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (!(config->storage_engine & engines[i].engine_flag) || engines[i].download_file == NULL)
      {
         continue;
      }

      if (engines[i].download_file(server, label, relative_path, local_path) == 0)
      {
         return 0;
      }
   }

   return 1;
}

int
pgmoneta_storage_remote_stage_file(int server, char* label, char* relative_path, char* local_path,
                                   char** staged_dir, char** staged_path)
{
   char* ws = NULL;
   char tmp_dir[MAX_PATH];
   char* target_dir = NULL;
   char* target_file = NULL;
   const char* slash = NULL;
   const char* filename = NULL;
   bool created = false;
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (staged_dir == NULL || staged_path == NULL || label == NULL || relative_path == NULL)
   {
      return 1;
   }

   *staged_dir = NULL;
   *staged_path = NULL;

   if (local_path != NULL && pgmoneta_exists(local_path))
   {
      *staged_path = strdup(local_path);
      return (*staged_path != NULL) ? 0 : 1;
   }

   ws = pgmoneta_get_server_workspace(server);
   if (ws == NULL)
   {
      pgmoneta_log_error("remote_stage_file: no workspace for %s", config->common.servers[server].name);
      return 1;
   }

   pgmoneta_snprintf(tmp_dir, sizeof(tmp_dir), "%s.tmp_file_%s_XXXXXX", ws, config->common.servers[server].name);
   free(ws);
   ws = NULL;

   if (mkdtemp(tmp_dir) == NULL)
   {
      pgmoneta_log_error("remote_stage_file: could not create staging directory %s", tmp_dir);
      return 1;
   }
   created = true;

   slash = strrchr(relative_path, '/');
   filename = (slash != NULL && *(slash + 1) != '\0') ? slash + 1 : relative_path;

   target_dir = pgmoneta_format_and_append(NULL, "%s/", tmp_dir);
   target_file = pgmoneta_format_and_append(NULL, "%s/%s", tmp_dir, filename);
   if (target_dir == NULL || target_file == NULL)
   {
      goto error;
   }

   if (pgmoneta_storage_remote_download_file(server, label, relative_path, target_file))
   {
      pgmoneta_log_error("remote_stage_file: failed to download %s for %s/%s",
                         relative_path, config->common.servers[server].name, label);
      goto error;
   }

   *staged_dir = target_dir;
   *staged_path = target_file;
   return 0;

error:
   free(target_dir);
   free(target_file);
   if (created)
   {
      pgmoneta_delete_directory(tmp_dir);
   }
   return 1;
}

int
pgmoneta_storage_remote_load_backup_info(int server, const char* staged_root, char* label, struct backup** backup)
{
   char* server_dir = NULL;
   struct backup* bck = NULL;

   if (backup == NULL || label == NULL)
   {
      return 1;
   }

   *backup = NULL;

   server_dir = pgmoneta_get_server_backup(server);
   if (server_dir != NULL)
   {
      pgmoneta_load_info(server_dir, label, &bck);
      free(server_dir);
   }

   if ((bck == NULL || strlen(bck->label) == 0) && staged_root != NULL)
   {
      free(bck);
      bck = NULL;
      pgmoneta_load_info((char*)staged_root, label, &bck);
   }

   if (bck == NULL || strlen(bck->label) == 0)
   {
      free(bck);
      return 1;
   }

   *backup = bck;
   return 0;
}

int
pgmoneta_storage_remote_resolve_backup_path(int server, const char* staged_root, char* label,
                                            const char* relative_path, char** root, char** path)
{
   char* candidate_root = NULL;
   char* candidate_path = NULL;

   if (path == NULL || label == NULL || relative_path == NULL)
   {
      return 1;
   }

   if (root != NULL)
   {
      *root = NULL;
   }
   *path = NULL;

   if (staged_root != NULL)
   {
      candidate_root = pgmoneta_format_and_append(NULL, "%s%s/", staged_root, label);
      candidate_path = pgmoneta_format_and_append(NULL, "%s%s", candidate_root, relative_path);
      if (candidate_root == NULL || candidate_path == NULL)
      {
         goto error;
      }

      if (pgmoneta_exists(candidate_path))
      {
         goto found;
      }

      free(candidate_root);
      free(candidate_path);
      candidate_root = NULL;
      candidate_path = NULL;
   }

   candidate_root = pgmoneta_get_server_backup_identifier(server, label);
   if (candidate_root == NULL)
   {
      return 1;
   }
   if (!pgmoneta_ends_with(candidate_root, "/"))
   {
      candidate_root = pgmoneta_append_char(candidate_root, '/');
   }
   candidate_path = pgmoneta_format_and_append(NULL, "%s%s", candidate_root, relative_path);
   if (candidate_root == NULL || candidate_path == NULL)
   {
      goto error;
   }

found:
   if (root != NULL)
   {
      *root = candidate_root;
   }
   else
   {
      free(candidate_root);
   }
   *path = candidate_path;
   return 0;

error:
   free(candidate_root);
   free(candidate_path);
   return 1;
}

int
pgmoneta_storage_remote_stage_backup(int server, struct backup* backup, struct art* nodes, char** staging)
{
   char* label_data = NULL;
   char* staged_base = NULL;
   char* staged_data = NULL;
   struct backup* curr = backup;
   struct backup* owned = NULL;
   struct backup* parent = NULL;
   struct deque* missing_labels = NULL;
   struct deque_iterator* iter = NULL;
   bool target_staged = false;
   int depth = 0;
   int engine_flag = STORAGE_ENGINE_NONE;
   struct main_configuration* config = (struct main_configuration*)shmem;

   if (staging == NULL)
   {
      return 1;
   }

   *staging = NULL;

   if (nodes == NULL || backup == NULL)
   {
      return 1;
   }

   if (pgmoneta_is_storage_engine_enabled(STORAGE_ENGINE_LOCAL))
   {
      return 0;
   }

   if (pgmoneta_deque_create(false, &missing_labels))
   {
      return 1;
   }

   while (curr != NULL)
   {
      parent = NULL;
      label_data = pgmoneta_get_server_backup_identifier_data(server, curr->label);
      if (label_data == NULL || !pgmoneta_exists(label_data))
      {
         if (pgmoneta_compare_string(curr->label, backup->label))
         {
            target_staged = true;
         }
         pgmoneta_deque_add(missing_labels, NULL, (uintptr_t)curr->label, ValueString);
      }
      free(label_data);
      label_data = NULL;

      if (curr->type != TYPE_INCREMENTAL)
      {
         break;
      }

      if (depth >= 256)
      {
         pgmoneta_log_error("remote_stage: incremental backup chain exceeded maximum depth for %s/%s",
                            config->common.servers[server].name, backup->label);
         goto error;
      }

      if (strlen(curr->parent_label) == 0)
      {
         pgmoneta_log_error("remote_stage: incremental backup %s/%s has empty parent label",
                            config->common.servers[server].name, curr->label);
         goto error;
      }

      if (pgmoneta_storage_remote_load_backup_info(server, NULL, curr->parent_label, &parent))
      {
         pgmoneta_log_error("remote_stage: parent backup %s/%s not found for %s",
                            config->common.servers[server].name, curr->parent_label, curr->label);
         goto error;
      }

      free(owned);
      owned = parent;
      curr = parent;
      depth++;
   }

   free(owned);
   owned = NULL;

   if (pgmoneta_deque_size(missing_labels) == 0)
   {
      pgmoneta_deque_destroy(missing_labels);
      return 0;
   }

   for (int i = 0; i < N_ENGINES; i++)
   {
      if ((config->storage_engine & engines[i].engine_flag) && engines[i].download != NULL)
      {
         engine_flag = engines[i].engine_flag;
         break;
      }
   }

   if (engine_flag == STORAGE_ENGINE_NONE)
   {
      pgmoneta_deque_destroy(missing_labels);
      return 0;
   }

   if (create_staging_root(server, staging))
   {
      goto error;
   }

   if (pgmoneta_deque_iterator_create(missing_labels, &iter))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(iter))
   {
      char* lbl = (char*)pgmoneta_value_data(iter->value);
      bool downloaded = false;

      for (int i = 0; i < N_ENGINES; i++)
      {
         if (!(config->storage_engine & engines[i].engine_flag) || engines[i].download == NULL)
         {
            continue;
         }

         if (pgmoneta_storage_remote_download_into(server, engines[i].engine_flag, lbl, *staging) == 0)
         {
            downloaded = true;
            break;
         }

         char* partial_dir = pgmoneta_format_and_append(NULL, "%s%s", *staging, lbl);
         if (partial_dir != NULL)
         {
            pgmoneta_delete_directory(partial_dir);
            free(partial_dir);
         }
      }

      if (!downloaded)
      {
         goto error;
      }
   }

   pgmoneta_deque_iterator_destroy(iter);
   iter = NULL;
   pgmoneta_deque_destroy(missing_labels);
   missing_labels = NULL;

   if (pgmoneta_art_insert(nodes, NODE_STAGED_ROOT, (uintptr_t)*staging, ValueString) ||
       pgmoneta_art_insert(nodes, NODE_STAGED, true, ValueBool))
   {
      goto error;
   }

   if (target_staged)
   {
      staged_base = pgmoneta_format_and_append(NULL, "%s%s/", *staging, backup->label);
      staged_data = pgmoneta_format_and_append(NULL, "%s%s/data/", *staging, backup->label);

      if (staged_base == NULL || staged_data == NULL ||
          pgmoneta_art_insert(nodes, NODE_SERVER_BACKUP, (uintptr_t)*staging, ValueString) ||
          pgmoneta_art_insert(nodes, NODE_BACKUP_BASE, (uintptr_t)staged_base, ValueString) ||
          pgmoneta_art_insert(nodes, NODE_BACKUP_DATA, (uintptr_t)staged_data, ValueString))
      {
         goto error;
      }

      free(staged_base);
      free(staged_data);
   }

   return 0;

error:
   pgmoneta_deque_iterator_destroy(iter);
   pgmoneta_deque_destroy(missing_labels);
   free(owned);
   free(staged_base);
   free(staged_data);
   pgmoneta_storage_remote_unstage(nodes, staging);
   return 1;
}

int
pgmoneta_storage_remote_cleanup(int server, char* label)
{
   int ret = 0;
   struct main_configuration* config = (struct main_configuration*)shmem;

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (!(config->storage_engine & engines[i].engine_flag))
      {
         continue;
      }

      if (engines[i].cleanup == NULL)
      {
         pgmoneta_log_warn("remote_cleanup: %s has no cleanup implementation; orphaned objects may remain for %s/%s",
                           engines[i].name, config->common.servers[server].name, label);
      }
      else if (engines[i].cleanup(server, label))
      {
         pgmoneta_log_warn("remote_cleanup: cleanup of %s failed; orphaned objects may remain for %s/%s",
                           engines[i].name, config->common.servers[server].name, label);
         ret = 1;
      }
   }

   return ret;
}

static char*
remote_upload_name(void)
{
   return "Remote";
}

static int
remote_upload_setup(char* name __attribute__((unused)), struct art* nodes)
{
   int server;
   char* label;
   struct main_configuration* config = (struct main_configuration*)shmem;

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("Remote storage engine (setup): %s/%s",
                      config->common.servers[server].name, label);
   return 0;
}

static int
remote_upload_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server;
   char* label;
   int n = 0;
   int n_parallel = 0;
   bool any_failed = false;
   struct remote_task tasks[N_ENGINES];
   struct workers* workers = NULL;
   struct backup* bck = NULL;
   struct main_configuration* config = (struct main_configuration*)shmem;

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   bck = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);

   pgmoneta_log_debug("Remote storage engine (execute): %s/%s",
                      config->common.servers[server].name, label);

   if (bck == NULL)
   {
      pgmoneta_log_error("remote_upload: no backup struct in nodes for %s/%s",
                         config->common.servers[server].name, label);
      return 1;
   }

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (config->storage_engine & engines[i].engine_flag)
      {
         n++;
         if (engines[i].capabilities & STORAGE_CAP_PARALLEL_SAFE)
         {
            n_parallel++;
         }
      }
   }

   if (n == 0)
   {
      return 0;
   }

   if (n_parallel > 0)
   {
      if (pgmoneta_workers_initialize(n_parallel, &workers))
      {
         pgmoneta_log_warn("remote_upload: could not create worker pool; running all backends serially");
         workers = NULL;
      }
   }

   n = 0;

   /* Dispatch parallel-safe engines to the pool */
   for (int i = 0; i < N_ENGINES; i++)
   {
      if (!(config->storage_engine & engines[i].engine_flag) ||
          !(engines[i].capabilities & STORAGE_CAP_PARALLEL_SAFE) ||
          workers == NULL)
      {
         continue;
      }

      tasks[n].common.workers = workers;
      tasks[n].engine = &engines[i];
      tasks[n].server = server;
      tasks[n].label = label;
      tasks[n].compression = bck->compression;
      tasks[n].encryption = bck->encryption;
      tasks[n].result = 1;
      tasks[n].elapsed = 0.0;

      if (pgmoneta_workers_add(workers, backend_task, (struct worker_common*)&tasks[n]))
      {
         pgmoneta_log_error("remote_upload: failed to queue task for %s backend", engines[i].name);
      }
      n++;
   }

   /* Run the rest in-thread while the pool works */
   for (int i = 0; i < N_ENGINES; i++)
   {
      if (!(config->storage_engine & engines[i].engine_flag) ||
          ((engines[i].capabilities & STORAGE_CAP_PARALLEL_SAFE) && workers != NULL))
      {
         continue;
      }

      tasks[n].common.workers = NULL;
      tasks[n].engine = &engines[i];
      tasks[n].server = server;
      tasks[n].label = label;
      tasks[n].compression = bck->compression;
      tasks[n].encryption = bck->encryption;
      tasks[n].result = 1;
      tasks[n].elapsed = 0.0;

      backend_task((struct worker_common*)&tasks[n]);
      n++;
   }

   /* Wait for tasks to finish */
   pgmoneta_workers_wait(workers);
   pgmoneta_workers_destroy(workers);

   /* Collect results */
   for (int i = 0; i < n; i++)
   {
      if (tasks[i].result != 0)
      {
         pgmoneta_log_error("remote_upload: %s upload failed for %s/%s",
                            tasks[i].engine->name,
                            config->common.servers[server].name,
                            label);
         any_failed = true;
      }
   }

   if (any_failed)
   {
      /* Atomic policy: sweep every backend on any failure. TODO: partial-success policy. */
      pgmoneta_storage_remote_cleanup(server, label);
      return 1;
   }

   /* Record per-backend timing on the live NODE_BACKUP struct */
   for (int i = 0; i < n; i++)
   {
      if (tasks[i].engine->engine_flag == STORAGE_ENGINE_SSH)
      {
         bck->remote_ssh_elapsed_time = tasks[i].elapsed;
      }
      else if (tasks[i].engine->engine_flag == STORAGE_ENGINE_S3)
      {
         bck->remote_s3_elapsed_time = tasks[i].elapsed;
      }
      else if (tasks[i].engine->engine_flag == STORAGE_ENGINE_AZURE)
      {
         bck->remote_azure_elapsed_time = tasks[i].elapsed;
      }
      else if (tasks[i].engine->engine_flag == STORAGE_ENGINE_GCS)
      {
         bck->remote_gcs_elapsed_time = tasks[i].elapsed;
      }
   }

   return 0;
}

static int
remote_upload_teardown(char* name __attribute__((unused)), struct art* nodes)
{
   int server;
   char* label;
   struct main_configuration* config = (struct main_configuration*)shmem;

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("Remote storage engine (teardown): %s/%s",
                      config->common.servers[server].name, label);

   maybe_delete_local_data(server, label);
   return 0;
}

/* Remove the local data/ dir unless local is a configured destination */
static void
maybe_delete_local_data(int server, char* label)
{
   char* root = NULL;

   if (pgmoneta_is_storage_engine_enabled(STORAGE_ENGINE_LOCAL))
   {
      return;
   }

   root = pgmoneta_get_server_backup_identifier_data(server, label);
   if (root != NULL)
   {
      pgmoneta_delete_directory(root);
      free(root);
   }
}

static char*
remote_delete_name(void)
{
   return PHASE_NAME_DELETE;
}

static int
remote_delete_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server;
   char* label;
   struct main_configuration* config = (struct main_configuration*)shmem;

#ifdef DEBUG
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("Remote storage engine (delete): %s/%s",
                      config->common.servers[server].name, label);

   return pgmoneta_storage_remote_cleanup(server, label);
}

static int
remote_noop(char* name __attribute__((unused)), struct art* nodes __attribute__((unused)))
{
   return 0;
}

static const char*
wal_basename(const char* path)
{
   const char* slash = NULL;

   if (path == NULL)
   {
      return NULL;
   }

   slash = strrchr(path, '/');
   return slash != NULL ? slash + 1 : path;
}

static bool
has_wal_segment_prefix(const char* name)
{
   if (name == NULL || strlen(name) < 24)
   {
      return false;
   }

   for (size_t i = 0; i < 24; i++)
   {
      if (!isxdigit((unsigned char)name[i]))
      {
         return false;
      }
   }

   return true;
}

bool
pgmoneta_wal_segment_is_older(const char* name, const char* srv_wal)
{
   const char* base = NULL;
   const char* oldest = NULL;
   bool is_partial = false;

   base = wal_basename(name);
   if (base == NULL || base[0] == '\0' || pgmoneta_ends_with((char*)base, ".history"))
   {
      return false;
   }

   if (!has_wal_segment_prefix(base))
   {
      return false;
   }

   is_partial = pgmoneta_ends_with((char*)base, ".partial");

   if (srv_wal == NULL)
   {
      return !is_partial;
   }

   oldest = wal_basename(srv_wal);
   if (oldest == NULL)
   {
      return false;
   }

   if (has_wal_segment_prefix(oldest))
   {
      return strncmp(base, oldest, 24) < 0;
   }

   return strcmp(base, oldest) < 0;
}

int
pgmoneta_storage_remote_wal_ship(int server, char* wal_dir, char* filename, bool partial)
{
   int rc = 0;

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (pgmoneta_is_storage_engine_enabled(engines[i].engine_flag) &&
          engines[i].wal_ship != NULL)
      {
         if (engines[i].wal_ship(server, wal_dir, filename, partial))
         {
            pgmoneta_log_error("Remote WAL ship (%s): failed for %s",
                               engines[i].name, filename != NULL ? filename : "(null)");
            rc = 1;
         }
      }
   }

   return rc;
}

int
pgmoneta_storage_remote_wal_delete_partial(int server, char* filename)
{
   int rc = 0;

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (pgmoneta_is_storage_engine_enabled(engines[i].engine_flag) &&
          engines[i].wal_delete_partial != NULL)
      {
         if (engines[i].wal_delete_partial(server, filename))
         {
            pgmoneta_log_warn("Remote WAL delete partial (%s): failed for %s",
                              engines[i].name, filename != NULL ? filename : "(null)");
            rc = 1;
         }
      }
   }

   return rc;
}

int
pgmoneta_storage_remote_wal_delete_older_than(int server, char* srv_wal)
{
   int rc = 0;

   for (int i = 0; i < N_ENGINES; i++)
   {
      if (pgmoneta_is_storage_engine_enabled(engines[i].engine_flag) &&
          engines[i].wal_delete_older_than != NULL)
      {
         if (engines[i].wal_delete_older_than(server, srv_wal))
         {
            pgmoneta_log_warn("Remote WAL retention (%s): cleanup failed", engines[i].name);
            rc = 1;
         }
      }
   }

   return rc;
}
