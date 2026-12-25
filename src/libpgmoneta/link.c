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
#include <files.h>
#include <link.h>
#include <logging.h>
#include <restore.h>
#include <utils.h>

/* system */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>

static void do_link(struct worker_common* wc);
static void do_relink(struct worker_common* wc);
static int relink_file(struct worker_input* wi);
static void remove_stale_tmp(char* tmp);
static int repoint(char* deleted, char* next, char* dir);
static void do_comparefiles(struct worker_common* wc);
static char* trim_suffix(char* str);
static int link_dispatch_task(struct workers* workers, void (*function)(struct worker_common*), struct worker_input* wi, bool* stop);

int
pgmoneta_link_manifest(char* base_from, char* base_to, char* from, struct art* changed, struct art* added, struct workers* workers, bool skip_restore_last)
{
   DIR* from_dir = opendir(from);
   char* from_entry = NULL;
   char* from_file = NULL;
   char* from_file_trimmed = NULL;
   char* to_entry = NULL;
   struct dirent* entry;
   struct stat statbuf;
   if (from_dir == NULL)
   {
      goto error;
   }

   while ((entry = readdir(from_dir)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      from_entry = pgmoneta_append(from_entry, from);
      if (!pgmoneta_ends_with(from, "/"))
      {
         from_entry = pgmoneta_append(from_entry, "/");
      }
      from_entry = pgmoneta_append(from_entry, entry->d_name);

      if (!stat(from_entry, &statbuf))
      {
         if (S_ISDIR(statbuf.st_mode))
         {
            if (pgmoneta_link_manifest(base_from, base_to, from_entry, changed, added, workers, skip_restore_last))
            {
               goto error;
            }
         }
         else
         {
            struct worker_input* wi = NULL;
            bool stop = false;
            from_file = pgmoneta_remove_prefix(from_entry, base_from);
            from_file_trimmed = trim_suffix(from_file);
            if (from_file == NULL || from_file_trimmed == NULL)
            {
               goto error;
            }
            // file in newer dir is not added nor changed, nor is an incremental file.
            // pg_wal is not part of the backup manifest, so its files cannot be
            // assumed to be identical to the previous backup - a WAL segment is
            // typically extended between two backups.
            if (!pgmoneta_art_contains_key(added, from_file_trimmed) &&
                !pgmoneta_art_contains_key(changed, from_file_trimmed) &&
                (!skip_restore_last || !pgmoneta_is_restore_last_name(from_file_trimmed)) &&
                !pgmoneta_is_incremental_path(from_file_trimmed) &&
                !pgmoneta_starts_with(from_file_trimmed, "pg_wal/"))
            {
               to_entry = pgmoneta_append(to_entry, base_to);
               if (!pgmoneta_ends_with(to_entry, "/"))
               {
                  to_entry = pgmoneta_append(to_entry, "/");
               }
               to_entry = pgmoneta_append(to_entry, from_file);
               if (pgmoneta_create_worker_input(NULL, from_entry, to_entry, 0, workers, &wi))
               {
                  goto error;
               }

               if (link_dispatch_task(workers, do_link, wi, &stop))
               {
                  goto error;
               }
               if (stop)
               {
                  free(from_entry);
                  free(from_file_trimmed);
                  free(from_file);
                  free(to_entry);
                  from_entry = NULL;
                  to_entry = NULL;
                  from_file = NULL;
                  from_file_trimmed = NULL;
                  break;
               }
            }
         }
      }

      free(from_entry);
      free(from_file_trimmed);
      free(from_file);
      free(to_entry);

      from_entry = NULL;
      to_entry = NULL;
      from_file = NULL;
      from_file_trimmed = NULL;
   }

   closedir(from_dir);

   return 0;

error:

   if (from_dir != NULL)
   {
      closedir(from_dir);
   }

   free(from_entry);
   free(from_file_trimmed);
   free(from_file);
   free(to_entry);

   return 1;
}

static void
do_link(struct worker_common* wc)
{
   struct worker_input* wi = (struct worker_input*)wc;
   char* target = NULL;

   if (pgmoneta_exists(wi->to))
   {
      if (pgmoneta_exists(wi->from))
      {
         pgmoneta_delete_file(wi->from, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", wi->from);
      }

      /* link to the file itself, not to the previous backup's link, so links stay one hop */
      if (pgmoneta_is_symlink(wi->to))
      {
         target = pgmoneta_get_symlink(wi->to);
      }
      pgmoneta_symlink_file(wi->from, target != NULL ? target : wi->to);
      free(target);
   }
   else
   {
      pgmoneta_log_debug("%s doesn't exists", wi->to);
   }

   free(wi);
}

int
pgmoneta_relink(char* from, char* to, struct workers* workers)
{
   DIR* from_dir = opendir(from);
   DIR* to_dir = opendir(to);
   char* from_entry = NULL;
   char* to_entry = NULL;
   struct dirent* entry;
   struct stat statbuf;

   if (from_dir == NULL)
   {
      goto error;
   }

   if (to_dir == NULL)
   {
      goto error;
   }

   while ((entry = readdir(from_dir)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      from_entry = pgmoneta_append(from_entry, from);
      if (!pgmoneta_ends_with(from, "/"))
      {
         from_entry = pgmoneta_append(from_entry, "/");
      }
      from_entry = pgmoneta_append(from_entry, entry->d_name);

      to_entry = pgmoneta_append(to_entry, to);
      if (!pgmoneta_ends_with(to, "/"))
      {
         to_entry = pgmoneta_append(to_entry, "/");
      }
      to_entry = pgmoneta_append(to_entry, entry->d_name);

      if (!lstat(from_entry, &statbuf))
      {
         if (S_ISDIR(statbuf.st_mode))
         {
#ifdef DEBUG
            pgmoneta_log_trace("FILETRACKER | %s | %s | %s | %s |", from_entry, to_entry, "Dir ", "Dir ");
#endif
            if (pgmoneta_relink(from_entry, to_entry, workers))
            {
               goto error;
            }
         }
         else
         {
            struct worker_input* wi = NULL;
            char* link = NULL;
            bool stop = false;

            link = pgmoneta_get_symlink(from_entry);
            if (pgmoneta_is_symlink(from_entry) && pgmoneta_is_directory(link))
            {
               free(link);
               link = NULL;
               if (pgmoneta_relink(from_entry, to_entry, workers))
               {
                  goto error;
               }
            }
            else
            {
               free(link);
               link = NULL;
               if (pgmoneta_create_worker_input(NULL, from_entry, to_entry, 0, workers, &wi))
               {
                  goto error;
               }

               if (workers == NULL)
               {
                  /* without workers nothing records a failure, so check it here */
                  int ret = relink_file(wi);

                  free(wi);
                  if (ret)
                  {
                     goto error;
                  }
               }
               else if (link_dispatch_task(workers, do_relink, wi, &stop))
               {
                  goto error;
               }
               if (stop)
               {
                  free(from_entry);
                  free(to_entry);
                  from_entry = NULL;
                  to_entry = NULL;
                  break;
               }
            }
         }
      }

      free(from_entry);
      free(to_entry);

      from_entry = NULL;
      to_entry = NULL;
   }

   if (from_dir != NULL)
   {
      closedir(from_dir);
   }

   if (to_dir != NULL)
   {
      closedir(to_dir);
   }

   return 0;

error:

   if (from_dir != NULL)
   {
      closedir(from_dir);
   }

   if (to_dir != NULL)
   {
      closedir(to_dir);
   }

   free(from_entry);
   free(to_entry);

   return 1;
}

static void
do_relink(struct worker_common* wc)
{
   struct worker_input* wi = (struct worker_input*)wc;

   if (relink_file(wi))
   {
      pgmoneta_record_failure(wi->common.workers != NULL ? wi->common.workers->outcome : NULL, "Relink failed: %s", wi->to);
   }

   free(wi);
}

/* a .tmp left by an earlier crash would make the link fail, and the copy
 * would write through it if it is a link */
static void
remove_stale_tmp(char* tmp)
{
   if (unlink(tmp) != 0)
   {
      errno = 0;
   }
}

static int
relink_file(struct worker_input* wi)
{
   char* link = NULL;
   char* tmp = NULL;
   struct stat from_stat;
   struct stat to_stat;

#ifdef DEBUG
   if (!pgmoneta_exists(wi->from))
   {
      pgmoneta_log_trace("FILETRACKER | Unk  | %s |", wi->from);
   }

   if (!pgmoneta_exists(wi->to))
   {
      pgmoneta_log_trace("FILETRACKER | Unk  | %s |", wi->to);
   }
#endif

   /* the newer backup skips a backup that isn't valid, so its link can be to the file of an older one */
   if (pgmoneta_is_symlink(wi->to) &&
       !stat(wi->from, &from_stat) && !stat(wi->to, &to_stat) &&
       (from_stat.st_dev != to_stat.st_dev || from_stat.st_ino != to_stat.st_ino))
   {
      return 0;
   }

   if (pgmoneta_is_symlink(wi->to))
   {
      if (pgmoneta_is_file(wi->from))
      {
#ifdef DEBUG
         pgmoneta_log_trace("FILETRACKER | %s | %s | %s | %s |", wi->from, wi->to,
                            pgmoneta_is_symlink(wi->from) ? "Syml" : "File", pgmoneta_is_symlink(wi->to) ? "Syml" : "File");

         pgmoneta_log_trace("FILETRACKER | Del  | %s |", wi->to);
         pgmoneta_log_trace("FILETRACKER | Copy | %s | %s |", wi->from, wi->to);
#endif
         /* copy next to the link and rename it over the link, so the link stays
          * if the copy fails, and a failure is seen before the backup is deleted */
         tmp = pgmoneta_append(tmp, wi->to);
         tmp = pgmoneta_append(tmp, ".tmp");
         if (tmp == NULL)
         {
            goto error;
         }
         remove_stale_tmp(tmp);

         if (pgmoneta_copy_file(wi->from, tmp, NULL))
         {
            pgmoneta_log_error("Relink: could not copy %s to %s", wi->from, tmp);
            pgmoneta_delete_file(tmp, NULL);
            goto error;
         }

         if (pgmoneta_move_file(tmp, wi->to))
         {
            pgmoneta_log_error("Relink: could not replace %s", wi->to);
            pgmoneta_delete_file(tmp, NULL);
            goto error;
         }
      }
      else
      {
         link = pgmoneta_get_symlink(wi->from);

         if (link != NULL)
         {
            /* same as above: the new link replaces the old one only once it exists */
            tmp = pgmoneta_append(tmp, wi->to);
            tmp = pgmoneta_append(tmp, ".tmp");
            if (tmp == NULL)
            {
               goto error;
            }
            remove_stale_tmp(tmp);

            if (pgmoneta_symlink_file(tmp, link) || pgmoneta_move_file(tmp, wi->to))
            {
               pgmoneta_log_error("Relink: could not link %s to %s", wi->to, link);
               pgmoneta_delete_file(tmp, NULL);
               goto error;
            }
#ifdef DEBUG
            pgmoneta_log_trace("FILETRACKER | Lnk | %s | %s |", wi->to, pgmoneta_is_symlink_valid(wi->to) ? "Yes " : "No  ");
            pgmoneta_log_trace("FILETRACKER | Lnk | %s | %s |", link, pgmoneta_is_symlink_valid(link) ? "Yes " : "No  ");
#endif
         }
         else
         {
            pgmoneta_log_debug("%s -> %s", wi->from, wi->to);
         }
      }
   }
   else
   {
      pgmoneta_log_debug("do_relink: %s -> %s", wi->from, wi->to);
   }

   free(link);
   free(tmp);
   return 0;

error:
   free(link);
   free(tmp);
   return 1;
}

int
pgmoneta_link_comparefiles(char* from, char* to, struct workers* workers)
{
   DIR* from_dir = opendir(from);
   char* from_entry = NULL;
   char* to_entry = NULL;
   struct dirent* entry;
   struct stat statbuf;

   if (from_dir == NULL)
   {
      goto error;
   }

   while ((entry = readdir(from_dir)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, "..") || pgmoneta_compare_string(entry->d_name, "data"))
      {
         continue;
      }

      from_entry = pgmoneta_append(from_entry, from);
      if (!pgmoneta_ends_with(from_entry, "/"))
      {
         from_entry = pgmoneta_append(from_entry, "/");
      }
      from_entry = pgmoneta_append(from_entry, entry->d_name);

      to_entry = pgmoneta_append(to_entry, to);
      if (!pgmoneta_ends_with(to_entry, "/"))
      {
         to_entry = pgmoneta_append(to_entry, "/");
      }
      to_entry = pgmoneta_append(to_entry, entry->d_name);

      if (!stat(from_entry, &statbuf))
      {
         if (S_ISDIR(statbuf.st_mode))
         {
            if (pgmoneta_link_comparefiles(from_entry, to_entry, workers))
            {
               goto error;
            }
         }
         else
         {
            struct worker_input* wi = NULL;
            bool stop = false;

            if (pgmoneta_create_worker_input(NULL, from_entry, to_entry, 0, workers, &wi))
            {
               goto error;
            }

            if (link_dispatch_task(workers, do_comparefiles, wi, &stop))
            {
               goto error;
            }
            if (stop)
            {
               free(from_entry);
               free(to_entry);
               from_entry = NULL;
               to_entry = NULL;
               break;
            }
         }
      }

      free(from_entry);
      free(to_entry);

      from_entry = NULL;
      to_entry = NULL;
   }

   closedir(from_dir);

   return 0;

error:

   if (from_dir != NULL)
   {
      closedir(from_dir);
   }

   free(from_entry);
   free(to_entry);

   return 1;
}

static void
do_comparefiles(struct worker_common* wc)
{
   struct worker_input* wi = (struct worker_input*)wc;
   bool equal;

   equal = pgmoneta_compare_files(wi->from, wi->to);

   if (equal)
   {
      if (pgmoneta_exists(wi->from))
      {
         pgmoneta_delete_file(wi->from, NULL);
      }
      else
      {
         pgmoneta_log_debug("%s doesn't exists", wi->from);
      }
      pgmoneta_symlink_file(wi->from, wi->to);
   }

   free(wi);
}

static char*
trim_suffix(char* str)
{
   struct main_configuration* config;
   char* res = NULL;
   char* suffix = NULL;
   bool has_suffix = false;

   if (str == NULL)
   {
      return NULL;
   }

   config = (struct main_configuration*)shmem;

   /* Special files should not have their suffixes trimmed */
   if (pgmoneta_compare_string(str, "backup_label") ||
       pgmoneta_compare_string(str, "backup_manifest"))
   {
      return pgmoneta_append(NULL, str);
   }

   if (pgmoneta_extraction_get_suffix(config->compression_type, config->common.encryption, &suffix))
   {
      return pgmoneta_append(NULL, str);
   }

   if (!pgmoneta_has_suffix(str, suffix, &has_suffix) && has_suffix)
   {
      res = pgmoneta_remove_suffix(str, suffix);
   }
   else
   {
      res = pgmoneta_append(NULL, str);
   }

   free(suffix);

   return res;
}

static int
link_dispatch_task(struct workers* workers, void (*function)(struct worker_common*), struct worker_input* wi, bool* stop)
{
   *stop = false;

   if (workers == NULL)
   {
      function((struct worker_common*)wi);
      return 0;
   }

   if (!pgmoneta_workers_outcome_ok(workers))
   {
      *stop = true;
      free(wi);
      return 0;
   }

   if (pgmoneta_workers_add(workers, function, (struct worker_common*)wi))
   {
      pgmoneta_log_error("Link: failed to enqueue worker task");
      free(wi);
      return 1;
   }

   return 0;
}

int
pgmoneta_relink_newer(char* deleted, char* next, char* newer)
{
   return repoint(deleted, next, newer);
}

static int
repoint(char* deleted, char* next, char* dir)
{
   DIR* d = opendir(dir);
   struct dirent* entry;
   struct stat statbuf;
   char* path = NULL;
   char* target = NULL;
   char* moved = NULL;
   size_t len = strlen(deleted);
   int ret = 0;

   if (d == NULL)
   {
      return 1;
   }

   while ((entry = readdir(d)))
   {
      if (pgmoneta_compare_string(entry->d_name, ".") || pgmoneta_compare_string(entry->d_name, ".."))
      {
         continue;
      }

      path = pgmoneta_append(path, dir);
      if (!pgmoneta_ends_with(dir, "/"))
      {
         path = pgmoneta_append(path, "/");
      }
      path = pgmoneta_append(path, entry->d_name);

      if (!lstat(path, &statbuf))
      {
         if (S_ISDIR(statbuf.st_mode))
         {
            if (repoint(deleted, next, path))
            {
               ret = 1;
            }
         }
         else if (S_ISLNK(statbuf.st_mode))
         {
            target = pgmoneta_get_symlink(path);

            /* a link into the deleted backup now belongs to the next one */
            if (target != NULL && pgmoneta_starts_with(target, deleted))
            {
               moved = pgmoneta_append(moved, next);
               moved = pgmoneta_append(moved, target + len);

               pgmoneta_delete_file(path, NULL);
               if (pgmoneta_symlink_file(path, moved))
               {
                  pgmoneta_log_error("repoint: failed to link %s -> %s", path, moved);
                  ret = 1;
               }
            }

            free(target);
            free(moved);
            target = NULL;
            moved = NULL;
         }
      }

      free(path);
      path = NULL;
   }

   closedir(d);

   return ret;
}
