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
#include <delete.h>
#include <logging.h>
#include <retention.h>
#include <utils.h>
#include <workflow.h>

/* system */
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char* retention_name(void);
static int retention_setup(char*, struct art*);
static int retention_execute(char*, struct art*);
static int retention_teardown(char*, struct art*);
static int retention_server(struct art* nodes);

struct workflow*
pgmoneta_create_retention(void)
{
   struct workflow* wf = NULL;

   wf = (struct workflow*)malloc(sizeof(struct workflow));

   if (wf == NULL)
   {
      return NULL;
   }

   wf->name = &retention_name;
   wf->setup = &retention_setup;
   wf->execute = &retention_execute;
   wf->teardown = &retention_teardown;
   wf->next = NULL;

   return wf;
}

static char*
retention_name(void)
{
   return WORKFLOW_NAME_RETENTION;
}

/**
 * The server the workflow runs for, or -1 for all servers
 */
static int
retention_server(struct art* nodes)
{
   if (nodes != NULL && pgmoneta_art_contains_key(nodes, NODE_SERVER_ID))
   {
      return (int)pgmoneta_art_search(nodes, NODE_SERVER_ID);
   }

   return -1;
}

static int
retention_setup(char* name __attribute__((unused)), struct art* nodes)
{
   int server = retention_server(nodes);
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);
#endif

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      if (server != -1 && i != server)
      {
         continue;
      }

      pgmoneta_log_debug("Retention (setup): %s", config->common.servers[i].name);
   }

   return 0;
}

static int
retention_execute(char* name __attribute__((unused)), struct art* nodes)
{
   char* d;
   int number_of_backups = 0;
   struct backup** backups = NULL;
   struct backup* child = NULL;
   bool* retention_keep = NULL;
   int server = retention_server(nodes);
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);
#endif

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      if (server != -1 && i != server)
      {
         continue;
      }

      int retention_days = -1;
      int retention_weeks = -1;
      int retention_months = -1;
      int retention_years = -1;

      pgmoneta_log_debug("Retention (execute): %s", config->common.servers[i].name);

      if (!config->common.servers[i].online)
      {
         pgmoneta_log_debug("Server %s is offline", config->common.servers[i].name);
         continue;
      }

      retention_days = config->common.servers[i].retention_days;
      if (retention_days <= 0)
      {
         retention_days = config->retention_days;
      }
      retention_weeks = config->common.servers[i].retention_weeks;
      if (retention_weeks <= 0)
      {
         retention_weeks = config->retention_weeks;
      }
      retention_months = config->common.servers[i].retention_months;
      if (retention_months <= 0)
      {
         retention_months = config->retention_months;
      }
      retention_years = config->common.servers[i].retention_years;
      if (retention_years <= 0)
      {
         retention_years = config->retention_years;
      }

      number_of_backups = 0;
      backups = NULL;

      d = pgmoneta_get_server_backup(i);

      pgmoneta_load_infos(d, &number_of_backups, &backups);

      if (number_of_backups > 0)
      {
         pgmoneta_mark_retention(i, time(NULL), retention_days, retention_weeks, retention_months,
                                 retention_years, number_of_backups, backups, &retention_keep);
         for (int j = 0; retention_keep != NULL && j < number_of_backups; j++)
         {
            if (!retention_keep[j])
            {
               pgmoneta_get_backup_child(i, backups[j], &child);
               // a backup can only be deleted if it has no child
               if (!backups[j]->keep && child == NULL)
               {
                  pgmoneta_log_trace("Retention: %s/%s (%s)", config->common.servers[i].name, backups[j]->label, atomic_load(&config->common.servers[i].repository) ? "Active" : "Inactive");

                  if (!atomic_load(&config->common.servers[i].repository))
                  {
                     pgmoneta_log_info("Retention: %s/%s", config->common.servers[i].name, backups[j]->label);
                     pgmoneta_delete(i, backups[j]->label);
                     break;
                  }
               }
               free(child);
               child = NULL;
            }
         }
      }

      pgmoneta_delete_wal(i);

      for (int j = 0; j < number_of_backups; j++)
      {
         free(backups[j]);
      }
      free(backups);

      if (config->common.servers[i].number_of_hot_standbys > 0)
      {
         char* srv = NULL;

         srv = pgmoneta_get_server_backup(i);

         if (!pgmoneta_load_infos(d, &number_of_backups, &backups))
         {
            if (number_of_backups == 0)
            {
               for (int j = 0; j < config->common.servers[i].number_of_hot_standbys; j++)
               {
                  char* hs = NULL;
                  hs = pgmoneta_append(hs, config->common.servers[i].hot_standby[j]);
                  if (!pgmoneta_ends_with(hs, "/"))
                  {
                     hs = pgmoneta_append_char(hs, '/');
                  }
                  if (pgmoneta_exists(hs))
                  {
                     pgmoneta_delete_directory(hs);
                     pgmoneta_log_info("Hot standby deleted: %s (directory %d: %s)",
                                       config->common.servers[i].name, j + 1, config->common.servers[i].hot_standby[j]);
                  }
                  free(hs);
               }
            }
         }

         for (int i = 0; i < number_of_backups; i++)
         {
            free(backups[i]);
         }
         free(backups);

         free(srv);
      }

      free(retention_keep);
      retention_keep = NULL;
      free(d);
      d = NULL;
   }

   return 0;
}

static int
retention_teardown(char* name __attribute__((unused)), struct art* nodes)
{
   int server = retention_server(nodes);
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

#ifdef DEBUG
   pgmoneta_dump_art(nodes);
#endif

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      if (server != -1 && i != server)
      {
         continue;
      }

      pgmoneta_log_debug("Retention (teardown): %s", config->common.servers[i].name);
   }

   return 0;
}

void
pgmoneta_mark_retention(int server, time_t reference_time, int retention_days, int retention_weeks, int retention_months,
                        int retention_years, int number_of_backups, struct backup** backups, bool** retention_keep)
{
   bool* keep = NULL;
   time_t t;
   char check_date[128];
   struct tm* time_info;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   *retention_keep = NULL;

   keep = (bool*)malloc(sizeof(bool) * number_of_backups);

   if (keep == NULL)
   {
      return;
   }

   for (int i = 0; i < number_of_backups; i++)
   {
      keep[i] = false;
   }
   t = reference_time;
   memset(&check_date[0], 0, sizeof(check_date));
   // retention for nearest days, always happen, so no need to check
   time_t tmp_time = t;
   tmp_time = tmp_time - (retention_days * 24 * 60 * 60);
   time_info = localtime(&tmp_time);
   strftime(&check_date[0], sizeof(check_date), "%Y%m%d%H%M%S", time_info);
   // this is the same logic as previous implementation
   // construct the timestamp 7 days before
   // and mark retain for backups later than that
   for (int j = number_of_backups - 1; j >= 0; j--)
   {
      if (strcmp(backups[j]->label, &check_date[0]) >= 0)
      {
         pgmoneta_log_trace("Skipped for deletion: %s/%s", config->common.servers[server].name, backups[j]->label);
         keep[j] = true;
      }
      else
      {
         pgmoneta_log_debug("Marked for deletion: %s/%s", config->common.servers[server].name, backups[j]->label);
      }
   }
   if (retention_weeks != -1)
   {
      // reset tmp time
      tmp_time = t;
      // use global variable k to traverse backups from latest to oldest
      int k = number_of_backups - 1;
      for (int j = 0; j < retention_weeks; j++)
      {
         /* Select Mondays by calendar date: fixed-length days can cross
          * midnight when the UTC offset changes. Normalize at noon. */
         struct tm monday = *localtime(&t);
         monday.tm_mday -= j * 7 + (monday.tm_wday + 6) % 7;
         monday.tm_hour = 12;
         monday.tm_min = 0;
         monday.tm_sec = 0;
         monday.tm_isdst = -1;
         tmp_time = mktime(&monday);
         time_info = localtime(&tmp_time);
         // scan will resume from where it left off in the previous loop
         // and try to find the first backup whose date with the new Monday
         while (k >= 0)
         {
            // find the latest label on that Monday
            // check backups from latest to earliest,
            // mark retain for the first backup whose date matches with that Monday
            struct tm backup_time_info = {0};
            // construct tm struct from the timestamp label
            strptime(backups[k]->label, "%Y%m%d%H%M%S", &backup_time_info);
            if (time_info->tm_year == backup_time_info.tm_year &&
                time_info->tm_yday == backup_time_info.tm_yday)
            {
               pgmoneta_log_trace("Skipped for deletion: %s/%s", config->common.servers[server].name, backups[k]->label);
               keep[k--] = true;
               break;
            }
            else if ((time_info->tm_year == backup_time_info.tm_year &&
                      time_info->tm_yday > backup_time_info.tm_yday) ||
                     time_info->tm_year > backup_time_info.tm_year)
            {
               // stop if one week's Monday doesn't backup and k goes too far back
               break;
            }
            k--;
         }
      }
   }
   if (retention_months != -1)
   {
      // use global variable k to traverse backups from latest to oldest
      int k = number_of_backups - 1;
      // get the time info for the current time
      time_info = localtime(&t);
      int cur_year = time_info->tm_year;
      int cur_month = time_info->tm_mon;

      for (int j = 0; j < retention_months; j++)
      {
         // first we look at the first day on this month,
         // then push the time one month back at a time
         if (j > 0)
         {
            cur_month--;
         }
         // if we cross years, change month to December of the previous year
         if (cur_month < 0)
         {
            cur_month = 11;
            cur_year--;
         }
         // scan through backups from latest to earliest,
         // scan will resume from where it left off in the previous loop
         // and try to find the first backup whose month and year matches with cur_month and cur_year
         while (k >= 0)
         {
            struct tm backup_time_info = {0};
            strptime(backups[k]->label, "%Y%m%d%H%M%S", &backup_time_info);
            // find the latest backup on the first day of that month
            if (cur_month == backup_time_info.tm_mon &&
                cur_year == backup_time_info.tm_year &&
                backup_time_info.tm_mday == 1)
            {
               pgmoneta_log_trace("Skipped for deletion: %s/%s", config->common.servers[server].name, backups[k]->label);
               keep[k--] = true;
               break;
            }
            else if ((cur_year == backup_time_info.tm_year &&
                      cur_month > backup_time_info.tm_mon) ||
                     cur_year > backup_time_info.tm_year)
            {
               // stop when k goes too far back
               break;
            }
            k--;
         }
      }
   }
   if (retention_years != -1)
   {
      int k = number_of_backups - 1;
      time_info = localtime(&t);
      int cur_year = time_info->tm_year;

      for (int j = 0; j < retention_years; j++)
      {
         // go to previous year
         if (j > 0)
         {
            cur_year--;
         }

         while (k >= 0)
         {
            struct tm backup_time_info = {0};
            strptime(backups[k]->label, "%Y%m%d%H%M%S", &backup_time_info);
            // find the latest backup on the first day of that year
            if (cur_year == backup_time_info.tm_year && backup_time_info.tm_yday == 0)
            {
               pgmoneta_log_trace("Skipped for deletion: %s/%s", config->common.servers[server].name, backups[k]->label);
               keep[k--] = true;
               break;
            }
            else if (cur_year > backup_time_info.tm_year)
            {
               // in case one year doesn't have backups and the pointer k goes too far back
               break;
            }
            k--;
         }
      }
   }

   // never delete the newest valid backup, otherwise a period of failed
   // (or missing) backups could age out the only restorable backup
   for (int j = number_of_backups - 1; j >= 0; j--)
   {
      if (backups[j]->valid == VALID_TRUE)
      {
         if (!keep[j])
         {
            pgmoneta_log_debug("Retention: keeping latest valid backup %s/%s", config->common.servers[server].name, backups[j]->label);
         }
         keep[j] = true;
         break;
      }
   }

   *retention_keep = keep;
}
