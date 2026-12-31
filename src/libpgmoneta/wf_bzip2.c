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
#include <compression.h>
#include <deque.h>
#include <logging.h>
#include <progress.h>
#include <utils.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static char* bzip2_name(void);
static int bzip2_execute_compress(char*, struct art*);
static int bzip2_execute_uncompress(char*, struct art*);

struct workflow*
pgmoneta_create_bzip2(bool compress)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &bzip2_name;
   wf->setup = &pgmoneta_common_setup;

   if (compress == true)
   {
      wf->execute = &bzip2_execute_compress;
   }
   else
   {
      wf->execute = &bzip2_execute_uncompress;
   }

   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

static char*
bzip2_name(void)
{
   return PHASE_NAME_BZIP2;
}

static int
bzip2_execute_compress(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double compression_bzip2_elapsed_time;
   char* d = NULL;
   char* backup_base = NULL;
   char* server_backup = NULL;
   char* tarfile = NULL;
   int hours;
   int minutes;
   double seconds;
   char elapsed[128];
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct deque* excludes = NULL;
   struct main_configuration* config;
   struct backup* backup = NULL;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);
   backup_base = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_BASE);
   server_backup = (char*)pgmoneta_art_search(nodes, NODE_SERVER_BACKUP);

   pgmoneta_log_debug("BZip2 (compress): %s/%s", config->common.servers[server].name, label);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   tarfile = (char*)pgmoneta_art_search(nodes, NODE_TARGET_FILE);

   if (tarfile == NULL)
   {
      number_of_workers = pgmoneta_get_number_of_workers(server);
      if (number_of_workers > 0)
      {
         pgmoneta_workers_initialize(number_of_workers, &workers);
      }

      if (pgmoneta_deque_create(true, &excludes))
      {
         goto error;
      }
      pgmoneta_deque_add(excludes, "backup.info", 0, ValueString);
      pgmoneta_deque_add(excludes, "backup.manifest", 0, ValueString);
      pgmoneta_deque_add(excludes, "backup.sha512", 0, ValueString);
      pgmoneta_deque_add(excludes, "backup.sha512.tmp", 0, ValueString);
      pgmoneta_deque_add(excludes, "backup.sha256", 0, ValueString);

      if (server >= 0 && pgmoneta_is_progress_enabled(server))
      {
         int file_count = pgmoneta_count_files(backup_base);
         pgmoneta_progress_set_total(server, file_count);
      }

      if (pgmoneta_compress_directory(server, backup_base, COMPRESSION_CLIENT_BZIP2, workers, excludes))
      {
         goto error;
      }

      if (workers != NULL)
      {
         pgmoneta_workers_wait(workers);
         if (!pgmoneta_workers_outcome_ok(workers))
         {
            pgmoneta_workers_transfer_failures(workers, nodes);
            goto error;
         }
      }
      pgmoneta_workers_destroy(workers);
      workers = NULL;

      pgmoneta_deque_destroy(excludes);
      excludes = NULL;
   }
   else
   {
      d = pgmoneta_append(d, tarfile);
      d = pgmoneta_append(d, ".bz2");

      if (pgmoneta_exists(d))
      {
         if (pgmoneta_exists(d))
         {
            pgmoneta_delete_file(d, NULL);
         }
         else
         {
            pgmoneta_log_debug("%s doesn't exists", d);
         }
      }

      if (pgmoneta_compress_file(tarfile, d, COMPRESSION_CLIENT_BZIP2, NULL))
      {
         goto error;
      }
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   compression_bzip2_elapsed_time = pgmoneta_compute_duration(start_t, end_t);

   hours = compression_bzip2_elapsed_time / 3600;
   minutes = ((int)compression_bzip2_elapsed_time % 3600) / 60;
   seconds = (int)compression_bzip2_elapsed_time % 60 + (compression_bzip2_elapsed_time - ((long)compression_bzip2_elapsed_time));

   memset(&elapsed[0], 0, sizeof(elapsed));
   sprintf(&elapsed[0], "%02i:%02i:%.4f", hours, minutes, seconds);

   pgmoneta_log_debug("Compression: %s/%s (Elapsed: %s)", config->common.servers[server].name, label, &elapsed[0]);

   if (tarfile == NULL)
   {
      backup->compression_bzip2_elapsed_time = compression_bzip2_elapsed_time;
      if (pgmoneta_save_info(server_backup, backup))
      {
         pgmoneta_log_error("Backup: %s/%s not found", config->common.servers[server].name, label);
         goto error;
      }
   }

   free(d);

   return 0;

error:

   if (excludes != NULL)
   {
      pgmoneta_deque_destroy(excludes);
   }

   if (number_of_workers > 0)
   {
      pgmoneta_workers_destroy(workers);
   }

   free(d);

   return 1;
}

static int
bzip2_execute_uncompress(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   char* base = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double decompression_bzip2_elapsed_time;
   int hours;
   int minutes;
   double seconds;
   char elapsed[128];
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
#endif

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);

   pgmoneta_log_debug("BZip2 (uncompress): %s/%s", config->common.servers[server].name, label);

   base = (char*)pgmoneta_art_search(nodes, NODE_TARGET_BASE);
   if (base == NULL)
   {
      base = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_BASE);
   }
   if (base == NULL)
   {
      base = (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA);
   }

   number_of_workers = pgmoneta_get_number_of_workers(server);
   if (number_of_workers > 0)
   {
      pgmoneta_workers_initialize(number_of_workers, &workers);
   }

   if (server >= 0 && pgmoneta_is_progress_enabled(server))
   {
      int file_count = pgmoneta_count_files(base);
      pgmoneta_progress_set_total(server, file_count);
   }

   if (pgmoneta_decompress_directory(server, base, COMPRESSION_CLIENT_BZIP2, workers, NULL))
   {
      goto error;
   }

   if (workers != NULL)
   {
      pgmoneta_workers_wait(workers);
      if (!pgmoneta_workers_outcome_ok(workers))
      {
         pgmoneta_workers_transfer_failures(workers, nodes);
         goto error;
      }
   }
   pgmoneta_workers_destroy(workers);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   decompression_bzip2_elapsed_time = pgmoneta_compute_duration(start_t, end_t);

   hours = decompression_bzip2_elapsed_time / 3600;
   minutes = ((int)decompression_bzip2_elapsed_time % 3600) / 60;
   seconds = (int)decompression_bzip2_elapsed_time % 60 + (decompression_bzip2_elapsed_time - ((long)decompression_bzip2_elapsed_time));

   memset(&elapsed[0], 0, sizeof(elapsed));
   sprintf(&elapsed[0], "%02i:%02i:%.4f", hours, minutes, seconds);

   pgmoneta_log_debug("Decompress: %s/%s (Elapsed: %s)", config->common.servers[server].name, label, &elapsed[0]);

   return 0;

error:

   if (number_of_workers > 0)
   {
      pgmoneta_workers_destroy(workers);
   }

   return 1;
}
