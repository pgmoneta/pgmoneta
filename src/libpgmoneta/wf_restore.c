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
#include <compression.h>
#include <extraction.h>
#include <files.h>
#include <logging.h>
#include <restore.h>
#include <utils.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static char* restore_name(void);
static int restore_execute(char*, struct art*);

static char* combine_incremental_name(void);
static int combine_incremental_execute(char*, struct art*);

static char* recovery_info_name(void);
static int recovery_info_execute(char*, struct art*);

static char* copy_wal_name(void);
static int copy_wal_execute(char*, struct art*);

static char* restore_excluded_files_name(void);
static int restore_excluded_files_execute(char*, struct art*);

static char* get_user_password(char* username);
static int create_signal(char* basedir, char* name);
static int copy_history_files(char* from, char* to);
static int write_recovery_targets(FILE* tfile, char* position);
static int quote_conf_value(const char* value, char* quoted, size_t size);
static char* append_conninfo_value(char* conninfo, char* key, char* value);

struct workflow*
pgmoneta_create_restore(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &restore_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &restore_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

struct workflow*
pgmoneta_create_combine_incremental(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &combine_incremental_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &combine_incremental_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

struct workflow*
pgmoneta_create_copy_wal(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &copy_wal_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &copy_wal_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

struct workflow*
pgmoneta_create_recovery_info(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &recovery_info_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &recovery_info_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

struct workflow*
pgmoneta_restore_excluded_files(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &restore_excluded_files_name;
   wf->setup = &pgmoneta_common_setup;
   wf->execute = &restore_excluded_files_execute;
   wf->teardown = &pgmoneta_common_teardown;
   wf->next = NULL;

   return wf;
}

static char*
restore_name(void)
{
   return PHASE_NAME_RESTORE;
}

static int
restore_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* directory = NULL;
   struct backup* backup = NULL;
   char* label = NULL;
   char* from = NULL;
   char* to = NULL;
   char* origwal = NULL;
   char* waldir = NULL;
   char* waltarget = NULL;
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, USER_POSITION));
   assert(pgmoneta_art_contains_key(nodes, NODE_TARGET_ROOT));
   assert(pgmoneta_art_contains_key(nodes, NODE_TARGET_BASE));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP_DATA));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   directory = (char*)pgmoneta_art_search(nodes, NODE_TARGET_ROOT);
   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);

   pgmoneta_log_debug("Restore (execute): %s/%s", config->common.servers[server].name, label);

   from = pgmoneta_append(from, (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA));
   to = (char*)pgmoneta_art_search(nodes, NODE_TARGET_BASE);

   pgmoneta_delete_directory(to);

   number_of_workers = pgmoneta_get_number_of_workers(server);
   if (number_of_workers > 0)
   {
      pgmoneta_workers_initialize(number_of_workers, &workers);
   }

   if (pgmoneta_copy_postgresql_restore(server, from, to, directory, label, backup, workers))
   {
      pgmoneta_log_error("Restore: Could not restore %s/%s", config->common.servers[server].name, label);
      goto error;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_transfer_failures(workers, nodes);
      goto error;
   }
   pgmoneta_workers_destroy(workers);

   free(from);
   free(origwal);
   free(waldir);
   free(waltarget);

   return 0;

error:

   if (number_of_workers > 0)
   {
      pgmoneta_workers_destroy(workers);
   }

   free(from);
   free(origwal);
   free(waldir);
   free(waltarget);

   return 1;
}

static char*
combine_incremental_name(void)
{
   return PHASE_NAME_COMBINE_INCREMENTAL;
}

static int
combine_incremental_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   bool incremental = false;
   bool combine_as_is = true;
   char* identifier = NULL;
   char* label = NULL;
   struct deque* prior_labels = NULL;
   char* input_dir = NULL;
   char* output_dir;
   char* base = NULL;
   struct backup* bck = NULL;
   struct json* manifest = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, USER_IDENTIFIER));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABELS));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, NODE_TARGET_ROOT));
   assert(pgmoneta_art_contains_key(nodes, NODE_MANIFEST));
   assert(pgmoneta_art_contains_key(nodes, NODE_COMBINE_AS_IS));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   identifier = (char*)pgmoneta_art_search(nodes, USER_IDENTIFIER);
   incremental = (bool)pgmoneta_art_search(nodes, NODE_INCREMENTAL_COMBINE);
   combine_as_is = (bool)pgmoneta_art_search(nodes, NODE_COMBINE_AS_IS);

   pgmoneta_log_debug("Combine incremental (execute): %s/%s", config->common.servers[server].name, identifier);
   bck = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);

   prior_labels = (struct deque*)pgmoneta_art_search(nodes, NODE_LABELS);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   if (prior_labels == NULL || pgmoneta_deque_size(prior_labels) < 1)
   {
      pgmoneta_log_error("Combine incremental: should have at least 1 previous backup");
      goto error;
   }

   input_dir = pgmoneta_get_server_backup_identifier_data(server, label);
   base = (char*)pgmoneta_art_search(nodes, NODE_TARGET_ROOT);
   output_dir = (char*)pgmoneta_art_search(nodes, NODE_TARGET_BASE);
   manifest = (struct json*)pgmoneta_art_search(nodes, NODE_MANIFEST);
   if (manifest == NULL)
   {
      goto error;
   }

   if (pgmoneta_exists(output_dir))
   {
      pgmoneta_delete_directory(output_dir);
   }

   for (uint64_t i = 0; i < bck->number_of_tablespaces; i++)
   {
      char tblspc[MAX_PATH];
      memset(tblspc, 0, MAX_PATH);
      if (!combine_as_is)
      {
         pgmoneta_snprintf(tblspc, MAX_PATH, "%s/%s-%s-%s",
                           base, config->common.servers[server].name, bck->label, bck->tablespaces[i]);
      }
      else
      {
         pgmoneta_snprintf(tblspc, MAX_PATH, "%s/%s", base, bck->tablespaces[i]);
      }
      if (pgmoneta_exists(tblspc))
      {
         pgmoneta_delete_directory(tblspc);
      }
   }

   if (pgmoneta_combine_backups(server, label, base, input_dir, output_dir, prior_labels, bck, manifest, incremental, combine_as_is, nodes))
   {
      goto error;
   }

   free(input_dir);
   return 0;

error:
   free(input_dir);
   return 1;
}

static char*
recovery_info_name(void)
{
   return PHASE_NAME_RECOVERY_INFO;
}

static int
recovery_info_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* label = NULL;
   char* base = NULL;
   char* position = NULL;
   bool primary = true;
   bool is_recovery_info = false;
   bool copy_wal = false;
   char buffer[256];
   char line[1024];
   char port[16];
   char* conninfo = NULL;
   char* quoted = NULL;
   char* f = NULL;
   FILE* ffile = NULL;
   char* t = NULL;
   FILE* tfile = NULL;
   char* path = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, USER_IDENTIFIER));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, NODE_TARGET_BASE));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   if (pgmoneta_art_contains_key(nodes, NODE_RECOVERY_INFO))
   {
      is_recovery_info = (bool)pgmoneta_art_search(nodes, NODE_RECOVERY_INFO);
   }
   base = (char*)pgmoneta_art_search(nodes, NODE_TARGET_BASE);
   if (pgmoneta_art_contains_key(nodes, USER_POSITION))
   {
      position = (char*)pgmoneta_art_search(nodes, USER_POSITION);
   }
   if (pgmoneta_art_contains_key(nodes, NODE_PRIMARY))
   {
      primary = (bool)pgmoneta_art_search(nodes, NODE_PRIMARY);
   }
   if (pgmoneta_art_contains_key(nodes, NODE_COPY_WAL))
   {
      copy_wal = (bool)pgmoneta_art_search(nodes, NODE_COPY_WAL);
   }

   pgmoneta_log_debug("Recovery (execute): %s/%s", config->common.servers[server].name, label);

   if (!is_recovery_info)
   {
      goto done;
   }

   if (!primary)
   {
      f = pgmoneta_append(f, base);
      if (!pgmoneta_ends_with(f, "/"))
      {
         f = pgmoneta_append(f, "/");
      }
      f = pgmoneta_append(f, "postgresql.conf");

      /* an incremental restore holds postgresql.conf back as .tmp until the workflow is done */
      if (!pgmoneta_exists(f))
      {
         f = pgmoneta_append(f, ".tmp");
      }

      t = pgmoneta_append(t, f);
      t = pgmoneta_append(t, ".tmp");

      if (pgmoneta_exists(f))
      {
         ffile = fopen(f, "r");
      }
      else
      {
         pgmoneta_log_error("%s does not exists", f);
         goto error;
      }

      if (pgmoneta_fopen_secure(t, "w", &tfile))
      {
         pgmoneta_log_error("Could not create %s", t);
         goto error;
      }

      if (ffile != NULL)
      {
         while ((fgets(&buffer[0], sizeof(buffer), ffile)) != NULL)
         {
            if (pgmoneta_starts_with(&buffer[0], "standby_mode") ||
                pgmoneta_starts_with(&buffer[0], "recovery_target") ||
                pgmoneta_starts_with(&buffer[0], "primary_conninfo") ||
                pgmoneta_starts_with(&buffer[0], "primary_slot_name"))
            {
               memset(&line[0], 0, sizeof(line));
               pgmoneta_snprintf(&line[0], sizeof(line), "#%s", &buffer[0]);
               fputs(&line[0], tfile);
            }
            else
            {
               fputs(&buffer[0], tfile);
            }
         }
      }

      if (position != NULL)
      {
         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "#\n");
         fputs(&line[0], tfile);

         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "# Generated by pgmoneta\n");
         fputs(&line[0], tfile);

         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "#\n");
         fputs(&line[0], tfile);

         /* quote each value for libpq, then the whole string for postgresql.conf,
          * so a password with a quote, a space or a backslash still works */
         memset(&port[0], 0, sizeof(port));
         pgmoneta_snprintf(&port[0], sizeof(port), "%d", config->common.servers[server].port);
         conninfo = append_conninfo_value(conninfo, "host", config->common.servers[server].host);
         conninfo = append_conninfo_value(conninfo, "port", &port[0]);
         conninfo = append_conninfo_value(conninfo, "user", config->common.servers[server].username);
         conninfo = append_conninfo_value(conninfo, "password", get_user_password(config->common.servers[server].username));
         conninfo = append_conninfo_value(conninfo, "application_name", config->common.servers[server].wal_slot);
         /* sized from the value, as a password can be up to MAX_PASSWORD_LENGTH */
         if (conninfo != NULL)
         {
            quoted = malloc(2 * strlen(conninfo) + 1);
         }
         if (quoted == NULL || quote_conf_value(conninfo, quoted, 2 * strlen(conninfo) + 1))
         {
            pgmoneta_log_error("Could not write primary_conninfo for %s", config->common.servers[server].name);
            goto error;
         }

         fputs("primary_conninfo = \'", tfile);
         fputs(quoted, tfile);
         fputs("\'\n", tfile);

         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "primary_slot_name = \'%s\'\n", config->common.servers[server].wal_slot);
         fputs(&line[0], tfile);

         if (write_recovery_targets(tfile, position))
         {
            goto error;
         }
      }

      if (ffile != NULL)
      {
         fclose(ffile);
         ffile = NULL;
      }
      if (tfile != NULL)
      {
         /* a failed fputs() leaves the error flag set; fclose() writes the last buffer */
         int write_failed = ferror(tfile);

         if (fclose(tfile) != 0 || write_failed)
         {
            pgmoneta_log_error("Could not write %s", t);
            tfile = NULL;
            goto error;
         }
         tfile = NULL;
      }

      if (pgmoneta_move_file(t, f))
      {
         goto error;
      }

      if (create_signal(base, "standby.signal"))
      {
         goto error;
      }
   }
   else
   {
      f = pgmoneta_append(f, base);
      if (!pgmoneta_ends_with(f, "/"))
      {
         f = pgmoneta_append(f, "/");
      }
      f = pgmoneta_append(f, "postgresql.auto.conf");

      t = pgmoneta_append(t, f);
      t = pgmoneta_append(t, ".tmp");

      if (pgmoneta_exists(f) || copy_wal)
      {
         if (pgmoneta_exists(f) && pgmoneta_fopen_secure(f, "r", &ffile))
         {
            pgmoneta_log_error("Could not open %s", f);
            goto error;
         }
         if (pgmoneta_fopen_secure(t, "w", &tfile))
         {
            pgmoneta_log_error("Could not create %s", t);
            goto error;
         }

         while (ffile != NULL && (fgets(&buffer[0], sizeof(buffer), ffile)) != NULL)
         {
            if (pgmoneta_starts_with(&buffer[0], "primary_conninfo") ||
                (copy_wal && (pgmoneta_starts_with(&buffer[0], "recovery_target") ||
                              pgmoneta_starts_with(&buffer[0], "restore_command"))))
            {
               memset(&line[0], 0, sizeof(line));
               pgmoneta_snprintf(&line[0], sizeof(line), "#%s", &buffer[0]);
               fputs(&line[0], tfile);
            }
            else
            {
               fputs(&buffer[0], tfile);
            }
         }

         if (copy_wal)
         {
            fputs("#\n# Generated by pgmoneta\n#\n", tfile);
            /* archive recovery requires a restore_command; when it fails PostgreSQL reads the segment from pg_wal */
            fputs("restore_command = 'false'\n", tfile);
            if (write_recovery_targets(tfile, position))
            {
               goto error;
            }
         }

         if (ffile != NULL)
         {
            fclose(ffile);
            ffile = NULL;
         }
         if (tfile != NULL)
         {
            /* a failed fputs() leaves the error flag set; fclose() writes the last buffer */
            int write_failed = ferror(tfile);

            if (fclose(tfile) != 0 || write_failed)
            {
               pgmoneta_log_error("Could not write %s", t);
               tfile = NULL;
               goto error;
            }
            tfile = NULL;
         }

         if (pgmoneta_move_file(t, f))
         {
            goto error;
         }
      }

      if (copy_wal && create_signal(base, "recovery.signal"))
      {
         goto error;
      }

      path = pgmoneta_append(path, base);
      if (!pgmoneta_ends_with(path, "/"))
      {
         path = pgmoneta_append(path, "/");
      }
      path = pgmoneta_append(path, "standby.signal");

      if (pgmoneta_exists(path))
      {
         pgmoneta_delete_file(path, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", path);
      }
   }

done:

   free(f);
   free(t);
   free(path);
   free(conninfo);
   free(quoted);

   return 0;

error:

   if (ffile != NULL)
   {
      fclose(ffile);
   }
   if (tfile != NULL)
   {
      fflush(tfile);
      fclose(tfile);
   }

   free(f);
   free(t);
   free(path);
   free(conninfo);
   free(quoted);

   return 1;
}

static char*
copy_wal_name(void)
{
   return PHASE_NAME_COPY_WAL;
}

static int
copy_wal_execute(char* name __attribute__((unused)), struct art* nodes)
{
   char* origwal = NULL;
   char* waldir = NULL;
   char* waltarget = NULL;
   char* directory = NULL;
   bool copy_wal = false;
   int server = 0;
   char* label = NULL;
   struct backup* backup = NULL;
   int number_of_workers = 0;
   struct workers* workers = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   assert(nodes != NULL);
   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, NODE_LABEL));
   assert(pgmoneta_art_contains_key(nodes, NODE_TARGET_ROOT));
   assert(pgmoneta_art_contains_key(nodes, NODE_BACKUP));
#endif

   copy_wal = (bool)pgmoneta_art_search(nodes, NODE_COPY_WAL);
   if (!copy_wal)
   {
      return 0;
   }

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   label = (char*)pgmoneta_art_search(nodes, NODE_LABEL);
   directory = (char*)pgmoneta_art_search(nodes, NODE_TARGET_ROOT);
   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);

   number_of_workers = pgmoneta_get_number_of_workers(server);
   if (number_of_workers > 0)
   {
      pgmoneta_workers_initialize(number_of_workers, &workers);
   }

   origwal = pgmoneta_get_server_backup_identifier_data_wal(server, label);
   waldir = pgmoneta_get_server_wal(server);

   waltarget = pgmoneta_append(waltarget, directory);
   waltarget = pgmoneta_append(waltarget, "/");
   waltarget = pgmoneta_append(waltarget, config->common.servers[server].name);
   waltarget = pgmoneta_append(waltarget, "-");
   waltarget = pgmoneta_append(waltarget, label);
   waltarget = pgmoneta_append(waltarget, "/pg_wal/");

   if (pgmoneta_copy_wal_files(server, waldir, waltarget, &backup->wal[0], workers))
   {
      goto error;
   }

   /* recovery_target_timeline needs the .history files to follow a later timeline */
   if (copy_history_files(waldir, waltarget))
   {
      goto error;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_transfer_failures(workers, nodes);
      goto error;
   }

   /* PostgreSQL reads plain segments from pg_wal: the copies keep the WAL archive's .aes and compression suffixes */
   if (pgmoneta_decrypt_directory(server, waltarget, workers, NULL))
   {
      pgmoneta_log_error("Could not decrypt the WAL in %s", waltarget);
      goto error;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_transfer_failures(workers, nodes);
      goto error;
   }

   if (pgmoneta_decompress_directory(server, waltarget, COMPRESSION_NONE, workers, NULL))
   {
      pgmoneta_log_error("Could not decompress the WAL in %s", waltarget);
      goto error;
   }

   pgmoneta_workers_wait(workers);
   if (workers != NULL && !pgmoneta_workers_outcome_ok(workers))
   {
      pgmoneta_workers_transfer_failures(workers, nodes);
      goto error;
   }
   pgmoneta_workers_destroy(workers);

   free(origwal);
   free(waldir);
   free(waltarget);
   return 0;

error:
   if (number_of_workers > 0)
   {
      pgmoneta_workers_destroy(workers);
   }
   free(origwal);
   free(waldir);
   free(waltarget);
   return 1;
}

static char*
restore_excluded_files_name(void)
{
   return PHASE_NAME_EXCLUDED_FILES;
}

static int
restore_excluded_files_execute(char* name __attribute__((unused)), struct art* nodes)
{
   int server = -1;
   char* identifier = NULL;
   char* from = NULL;
   char* to = NULL;
   char* suffix = NULL;
   struct backup* backup = NULL;
   char** restore_last_files_names = NULL;
   struct main_configuration* config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);

   assert(pgmoneta_art_contains_key(nodes, NODE_SERVER_ID));
   assert(pgmoneta_art_contains_key(nodes, USER_IDENTIFIER));
#endif

   server = (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   identifier = (char*)pgmoneta_art_search(nodes, USER_IDENTIFIER);

   pgmoneta_log_debug("Excluded (execute): %s/%s", config->common.servers[server].name, identifier);

   if (pgmoneta_get_restore_last_files_names(&restore_last_files_names))
   {
      goto error;
   }

   backup = (struct backup*)pgmoneta_art_search(nodes, NODE_BACKUP);

   if (pgmoneta_extraction_get_suffix(backup->compression, backup->encryption, &suffix))
   {
      goto error;
   }

   from = pgmoneta_append(from, (char*)pgmoneta_art_search(nodes, NODE_BACKUP_DATA));
   to = pgmoneta_append(to, (char*)pgmoneta_art_search(nodes, NODE_TARGET_BASE));

   bool progress_enabled = (server >= 0 && pgmoneta_is_progress_enabled(server));
   if (progress_enabled)
   {
      int number_of_elements = pgmoneta_get_restore_last_files_num();
      pgmoneta_progress_set_total(server, number_of_elements);
   }

   for (int i = 0; restore_last_files_names[i] != NULL; i++)
   {
      char* from_file = NULL;
      char* to_file = NULL;

      from_file = pgmoneta_append(from_file, from);
      from_file = pgmoneta_append(from_file, restore_last_files_names[i]);
      from_file = pgmoneta_append(from_file, suffix);

      to_file = pgmoneta_append(to_file, to);
      to_file = pgmoneta_append(to_file, restore_last_files_names[i]);
      to_file = pgmoneta_append(to_file, suffix);

      pgmoneta_log_trace("Excluded: %s -> %s", from_file, to_file);

      /* Nothing is left to remove afterwards: a compressed or encrypted copy
       * that the restore step put in the target is extracted, and removed, by
       * the decompression/decryption step, and without compression and
       * encryption the file written here is the only copy */

      if (pgmoneta_extract_file(from_file, 0, true, NULL, &to_file))
      {
         pgmoneta_log_error("Restore: Could not copy file %s to %s", from_file, to_file);
         free(from_file);
         free(to_file);
         goto error;
      }

      free(from_file);
      free(to_file);

      if (progress_enabled)
      {
         pgmoneta_progress_increment(server, 1);
      }
   }

   for (int i = 0; restore_last_files_names[i] != NULL; i++)
   {
      free(restore_last_files_names[i]);
   }
   free(restore_last_files_names);
   free(from);
   free(to);
   free(suffix);

   return 0;

error:

   for (int i = 0; restore_last_files_names[i] != NULL; i++)
   {
      free(restore_last_files_names[i]);
   }
   free(restore_last_files_names);
   free(from);
   free(to);
   free(suffix);

   return 1;
}

static char*
get_user_password(char* username)
{
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   for (int i = 0; i < config->common.number_of_users; i++)
   {
      if (pgmoneta_compare_string(&config->common.users[i].username[0], username))
      {
         return &config->common.users[i].password[0];
      }
   }

   return NULL;
}

static int
create_signal(char* basedir, char* name)
{
   char* f = NULL;
   int fd = 0;

   f = pgmoneta_append(f, basedir);
   if (!pgmoneta_ends_with(f, "/"))
   {
      f = pgmoneta_append(f, "/");
   }
   f = pgmoneta_append(f, name);

   if ((fd = creat(f, 0600)) < 0)
   {
      pgmoneta_log_error("Unable to create: %s", f);
      free(f);
      return 1;
   }

   close(fd);
   free(f);
   return 0;
}

/*
 * Append key='value' to a libpq connection string. A quote and a backslash
 * in the value are escaped with a backslash. A NULL value is left out.
 *
 * @return The connection string
 */
static char*
append_conninfo_value(char* conninfo, char* key, char* value)
{
   if (value == NULL)
   {
      return conninfo;
   }

   if (conninfo != NULL)
   {
      conninfo = pgmoneta_append_char(conninfo, ' ');
   }
   conninfo = pgmoneta_append(conninfo, key);
   conninfo = pgmoneta_append(conninfo, "='");
   for (size_t i = 0; value[i] != '\0'; i++)
   {
      if (value[i] == '\'' || value[i] == '\\')
      {
         conninfo = pgmoneta_append_char(conninfo, '\\');
      }
      conninfo = pgmoneta_append_char(conninfo, value[i]);
   }
   conninfo = pgmoneta_append_char(conninfo, '\'');

   return conninfo;
}

/*
 * Quote a value for postgresql.auto.conf. The value is written between
 * single quotes, so a quote is doubled and a backslash is escaped.
 * Control characters can't be represented on a single line.
 *
 * @return 0 upon success, 1 if the value has a control character or doesn't fit
 */
static int
quote_conf_value(const char* value, char* quoted, size_t size)
{
   size_t j = 0;

   for (size_t i = 0; value[i] != '\0'; i++)
   {
      unsigned char c = (unsigned char)value[i];

      if (c < 0x20 || c == 0x7f)
      {
         return 1;
      }

      if (c == '\'' || c == '\\')
      {
         if (j + 2 >= size)
         {
            return 1;
         }
         quoted[j++] = (char)c;
         quoted[j++] = (char)c;
      }
      else
      {
         if (j + 1 >= size)
         {
            return 1;
         }
         quoted[j++] = (char)c;
      }
   }

   quoted[j] = '\0';

   return 0;
}

/*
 * A key that is not one of the known recovery options is written as is,
 * so it has to look like a PostgreSQL parameter name
 */
static bool
is_conf_key(const char* key)
{
   if (key[0] == '\0')
   {
      return false;
   }

   for (size_t i = 0; key[i] != '\0'; i++)
   {
      char c = key[i];

      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.'))
      {
         return false;
      }
   }

   return true;
}

static int
write_recovery_targets(FILE* tfile, char* position)
{
   char tokens[512];
   char line[2048];
   char quoted[1024];
   bool mode = false;
   char* ptr = NULL;
   size_t len = 0;

   len = strlen(position);
   if (len >= sizeof(tokens))
   {
      pgmoneta_log_error("Restore: The position is too long (%zu bytes, the maximum is %zu)", len, sizeof(tokens) - 1);
      return 1;
   }

   memset(&tokens[0], 0, sizeof(tokens));
   memcpy(&tokens[0], position, len);

   ptr = strtok(&tokens[0], ",");

   while (ptr != NULL)
   {
      char key[256];
      char value[256];
      char* equal = NULL;
      size_t key_len = 0;
      size_t value_len = 0;

      memset(&key[0], 0, sizeof(key));
      memset(&value[0], 0, sizeof(value));

      equal = strchr(ptr, '=');

      key_len = equal == NULL ? strlen(ptr) : (size_t)(equal - ptr);
      value_len = equal == NULL ? 0 : strlen(equal + 1);

      if (key_len >= sizeof(key) || value_len >= sizeof(value))
      {
         pgmoneta_log_error("Restore: A recovery option in the position is too long");
         return 1;
      }

      memcpy(&key[0], ptr, key_len);
      if (value_len > 0)
      {
         memcpy(&value[0], equal + 1, value_len);
      }

      if (quote_conf_value(&value[0], &quoted[0], sizeof(quoted)))
      {
         pgmoneta_log_error("Restore: Invalid value for the recovery option '%s'", &key[0]);
         return 1;
      }

      if (pgmoneta_compare_string(&key[0], "current") || pgmoneta_compare_string(&key[0], "immediate"))
      {
         if (!mode)
         {
            memset(&line[0], 0, sizeof(line));
            pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target = \'immediate\'\n");
            fputs(&line[0], tfile);

            mode = true;
         }
      }
      else if (pgmoneta_compare_string(&key[0], "name"))
      {
         if (!mode)
         {
            memset(&line[0], 0, sizeof(line));
            pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_name = \'%s\'\n", &quoted[0]);
            fputs(&line[0], tfile);

            mode = true;
         }
      }
      else if (pgmoneta_compare_string(&key[0], "xid"))
      {
         if (!mode)
         {
            memset(&line[0], 0, sizeof(line));
            pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_xid = \'%s\'\n", &quoted[0]);
            fputs(&line[0], tfile);

            mode = true;
         }
      }
      else if (pgmoneta_compare_string(&key[0], "lsn"))
      {
         if (!mode)
         {
            memset(&line[0], 0, sizeof(line));
            pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_lsn = \'%s\'\n", &quoted[0]);
            fputs(&line[0], tfile);

            mode = true;
         }
      }
      else if (pgmoneta_compare_string(&key[0], "time"))
      {
         if (!mode)
         {
            memset(&line[0], 0, sizeof(line));
            pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_time = \'%s\'\n", &quoted[0]);
            fputs(&line[0], tfile);

            mode = true;
         }
      }
      else if (pgmoneta_compare_string(&key[0], "primary") || pgmoneta_compare_string(&key[0], "replica"))
      {
         /* Ok */
      }
      else if (pgmoneta_compare_string(&key[0], "inclusive"))
      {
         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_inclusive = \'%s\'\n", value_len > 0 ? &quoted[0] : "on");
         fputs(&line[0], tfile);
      }
      else if (pgmoneta_compare_string(&key[0], "timeline"))
      {
         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_timeline = \'%s\'\n", value_len > 0 ? &quoted[0] : "latest");
         fputs(&line[0], tfile);
      }
      else if (pgmoneta_compare_string(&key[0], "action"))
      {
         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "recovery_target_action = \'%s\'\n", value_len > 0 ? &quoted[0] : "pause");
         fputs(&line[0], tfile);
      }
      else
      {
         if (!is_conf_key(&key[0]))
         {
            pgmoneta_log_error("Restore: Invalid recovery option in the position");
            return 1;
         }

         memset(&line[0], 0, sizeof(line));
         pgmoneta_snprintf(&line[0], sizeof(line), "%s = \'%s\'\n", &key[0], &quoted[0]);
         fputs(&line[0], tfile);
      }

      ptr = strtok(NULL, ",");
   }

   return 0;
}

static int
copy_history_files(char* from, char* to)
{
   struct deque* files = NULL;
   struct deque_iterator* it = NULL;
   char* ff = NULL;
   char* tf = NULL;

   if (pgmoneta_get_files(PGMONETA_FILE_TYPE_ALL, from, false, &files))
   {
      pgmoneta_log_error("Could not list %s", from);
      goto error;
   }

   if (pgmoneta_deque_iterator_create(files, &it))
   {
      goto error;
   }

   while (pgmoneta_deque_iterator_next(it))
   {
      char* name = (char*)it->value->data;

      if (strstr(name, ".history") == NULL)
      {
         continue;
      }

      ff = pgmoneta_append(NULL, from);
      if (!pgmoneta_ends_with(ff, "/"))
      {
         ff = pgmoneta_append(ff, "/");
      }
      ff = pgmoneta_append(ff, name);

      tf = pgmoneta_append(NULL, to);
      if (!pgmoneta_ends_with(tf, "/"))
      {
         tf = pgmoneta_append(tf, "/");
      }
      tf = pgmoneta_append(tf, name);

      if (pgmoneta_copy_file(ff, tf, NULL))
      {
         pgmoneta_log_error("Could not copy %s to %s", ff, tf);
         goto error;
      }

      free(ff);
      ff = NULL;
      free(tf);
      tf = NULL;
   }

   pgmoneta_deque_iterator_destroy(it);
   pgmoneta_deque_destroy(files);

   return 0;

error:

   free(ff);
   free(tf);
   pgmoneta_deque_iterator_destroy(it);
   pgmoneta_deque_destroy(files);

   return 1;
}
