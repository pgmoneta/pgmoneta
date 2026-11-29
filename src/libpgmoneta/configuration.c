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
#include <aes.h>
#include <clustering.h>
#include <compression.h>
#include <configuration.h>
#include <json.h>
#include <logging.h>
#include <management.h>
#include <memory.h>
#include <network.h>
#include <security.h>
#include <shmem.h>
#include <tablespace.h>
#include <utils.h>
#include <value.h>
#include <utf8.h>

/* system */
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef HAVE_SYSTEMD
#include <systemd/sd-daemon.h>
#endif

#define NAME        "configuration"
#define LINE_LENGTH 512

/*
 * Credential files (users/admins) store each entry as
 * "username:base64(AES-256-GCM(password))". A password near MAX_PASSWORD_LENGTH
 * (cloud IAM DB-auth tokens) expands under encryption + base64 well beyond
 * LINE_LENGTH, so these files are read with a dedicated, larger line buffer.
 */
#define MAX_USER_LINE_LENGTH 16384

static int extract_syskey_value(char* str, char** key, char** value);
static void extract_key_value(char* str, char** key, char** value);
static int as_int(char* str, int* i);
static int as_bool(char* str, bool* b);
static int as_logging_type(char* str);
static int as_logging_level(char* str);
static int as_logging_mode(char* str);
static int as_hugepage(char* str);
static int as_direct_io(char* str);
static int as_compression(char* str, int* compression);
static int as_storage_engine(char* str);
static char* as_ciphers(char* str);
static int as_encryption_mode(char* str, int* encryption);
static int as_management_encryption(char* str, int* encryption);
static int as_management_compression(char* str, int* compression);
static int as_output_format(char* str);
static unsigned int as_update_process_title(char* str, unsigned int default_policy);
static int as_logging_rotation_size(char* str, int* size);
static int as_seconds(char* str, pgmoneta_time_t* time, pgmoneta_time_t default_age);
static int as_bytes(char* str, int* bytes, int default_bytes);
static int as_retention_value(char* str, int* value);
static int as_retention(char* str, int* days, int* weeks, int* months, int* years);
static int as_create_slot(char* str, int* create_slot);
static int as_clustering(char* str, int* c);
static char* get_retention_string(int rt_days, int rt_weeks, int rt_months, int rt_year);

static bool transfer_configuration(struct main_configuration* config, struct main_configuration* reload);
static int copy_server(struct server* dst, struct server* src);
static void copy_user(struct user* dst, struct user* src);
static int restart_bool(char* name, bool e, bool n);
static int restart_int(char* name, int e, int n);
static int restart_string(char* name, char* e, char* n);
static int restart_time(char* name, pgmoneta_time_t e, pgmoneta_time_t n, bool requires_restart);

static void add_configuration_response(struct json* res);
static void add_servers_configuration_response(struct json* res);

static int to_compression(char* where, int value);
static int to_encryption(char* where, int value);
static int to_storage_engine(char* where, int value);
static int to_create_slot(char* where, int value);
static int to_clustering(char* where, int value);
static int to_hugepage(char* where, int value);
static int to_direct_io(char* where, int value);
static int to_log_type(char* where, int value);
static int to_log_level(char* where, int value);
static int to_log_mode(char* where, int value);
static int to_update_process_title(char* where, int value);

static int apply_configuration(char* config_key, char* config_value, struct config_key_info* key_info, bool* restart_required);

static int apply_main_configuration(struct main_configuration* config, struct server* srv, char* section, char* key, char* value);
static int write_config_value(char* buffer, char* config_key, size_t buffer_size);
static bool is_valid_config_key(const char* config_key, struct config_key_info* key_info);
static bool is_empty_string(char* s);
static int remove_leading_whitespace_and_comments(char* s, char** trimmed_line);

static void split_extra(char* extra, char res[MAX_EXTRA][MAX_EXTRA_PATH], int* count);

/**
 *
 */
int
pgmoneta_validate_config_file(char* path)
{
   if (path == NULL)
   {
      return EINVAL;
   }

   if (!pgmoneta_exists(path))
   {
      return ENOENT;
   }

   if (!pgmoneta_is_file(path))
   {
      return ENOENT;
   }

   if (access(path, R_OK) != 0)
   {
      return EACCES;
   }

   if (pgmoneta_is_binary_file(path))
   {
      return EINVAL;
   }

   return 0;
}

/**
 *
 */
int
pgmoneta_init_main_configuration(void* shm)
{
   char* home_dir = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shm;

   config->running = true;

   config->compression_type = COMPRESSION_CLIENT_ZSTD;
   config->compression_level = 3;

   config->common.encryption = ENCRYPTION_NONE;

   config->storage_engine = STORAGE_ENGINE_LOCAL;

   config->workers = 0;
   config->console = 0;

   config->retention_days = 7;
   config->retention_weeks = -1;
   config->retention_months = -1;
   config->retention_years = -1;
   config->retention_interval = 300;

   config->tls = false;

   config->blocking_timeout = PGMONETA_TIME_SEC(DEFAULT_BLOCKING_TIMEOUT);
   config->authentication_timeout = PGMONETA_TIME_SEC(5);

   home_dir = pgmoneta_get_home_directory();
   memcpy(&config->common.home_dir, home_dir, strlen(home_dir));

   config->common.keep_alive = true;
   config->common.nodelay = true;
   config->common.non_blocking = true;
   config->backlog = 16;
   config->hugepage = HUGEPAGE_TRY;
   config->common.direct_io = DIRECT_IO_OFF;

   config->update_process_title = UPDATE_PROCESS_TITLE_VERBOSE;

   config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_INFO;
   config->common.log_mode = PGMONETA_LOGGING_MODE_APPEND;
   atomic_init(&config->common.log_lock, STATE_FREE);

   config->max_rate = 0;

   config->clustering = 0;
   memset(config->clustering_id, 0, sizeof(config->clustering_id));
   memset(config->clustering_nodes, 0, sizeof(config->clustering_nodes));
   memset(config->clustering_base_dir, 0, sizeof(config->clustering_base_dir));
   config->common.number_of_nodes = 0;

   config->verification = PGMONETA_TIME_DISABLED;

#ifdef DEBUG
   config->link = true;
#endif

   free(home_dir);

   return 0;
}

/**
 *
 */
int
pgmoneta_read_main_configuration(void* shm, char* filename)
{
   FILE* file;
   char section[LINE_LENGTH];
   char line[LINE_LENGTH];
   char* trimmed_line = NULL;
   char* key = NULL;
   char* value = NULL;
   char* ptr = NULL;
   size_t max;
   struct main_configuration* config;
   int idx_server = 0;
   struct server srv = {0};

   file = fopen(filename, "r");

   if (!file)
   {
      return 1;
   }

   memset(&section, 0, LINE_LENGTH);
   config = (struct main_configuration*)shm;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            free(trimmed_line);
            trimmed_line = NULL;
            continue;
         }

         if (trimmed_line[0] == '[')
         {
            ptr = strchr(trimmed_line, ']');
            if (ptr)
            {
               memset(&section, 0, LINE_LENGTH);
               max = ptr - trimmed_line - 1;
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(&section, trimmed_line + 1, max);
               if (strcmp(section, "pgmoneta") && strcmp(section, "pgmoneta-walbridge") && strcmp(section, "muse"))
               {
                  if (idx_server > 0 && idx_server <= NUMBER_OF_SERVERS)
                  {
                     memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
                  }
                  else if (idx_server > NUMBER_OF_SERVERS)
                  {
                     warnx("Maximum number of servers exceeded");
                  }

                  memset(&srv, 0, sizeof(struct server));
                  memcpy(&srv.name, &section, strlen(section));

                  srv.online = false;
                  srv.primary = false;
                  atomic_init(&srv.repository, false);
                  atomic_init(&srv.repository_pid, 0);
                  atomic_init(&srv.wal_repository, false);
                  srv.active_backup = false;
                  srv.active_restore = false;
                  srv.active_archive = false;
                  srv.active_delete = false;
                  srv.active_retention = false;
                  srv.wal_streaming = -1;
                  srv.valid = false;
                  srv.fips_enabled = SERVER_FIPS_UNKNOWN;
                  srv.cur_timeline = 1;
                  atomic_init(&srv.operation_count, 0);
                  atomic_init(&srv.failed_operation_count, 0);
                  atomic_init(&srv.last_operation_time, 0);
                  atomic_init(&srv.last_failed_operation_time, 0);
                  memset(srv.wal_shipping, 0, MAX_PATH);
                  srv.workers = -1;
                  srv.clustering = CLUSTERING_UNKNOWN;
                  srv.max_rate = -1;
                  srv.progress_enabled = -1;
                  idx_server++;
               }
            }
         }
         else
         {
            if (pgmoneta_starts_with(trimmed_line, "unix_socket_dir") || pgmoneta_starts_with(trimmed_line, "base_dir") || pgmoneta_starts_with(trimmed_line, "workspace") || pgmoneta_starts_with(trimmed_line, "ssh_base_dir") || pgmoneta_starts_with(trimmed_line, "ssh_private_key_file") || pgmoneta_starts_with(trimmed_line, "ssh_public_key_file") || pgmoneta_starts_with(trimmed_line, "log_path") || pgmoneta_starts_with(trimmed_line, "tls_cert_file") || pgmoneta_starts_with(trimmed_line, "tls_key_file") || pgmoneta_starts_with(trimmed_line, "tls_ca_file") || pgmoneta_starts_with(trimmed_line, "pidfile") || pgmoneta_starts_with(trimmed_line, "clustering_base_dir"))
            {
               extract_syskey_value(trimmed_line, &key, &value);
            }
            else
            {
               extract_key_value(trimmed_line, &key, &value);
            }

            if (key && value)
            {
               bool unknown = false;

               /* printf("|%s|%s|\n", key, value); */

               if (pgmoneta_compare_string(key, "host"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->host, value, max);
                  }
                  else if (pgmoneta_compare_string(section, "pgmoneta-walbridge"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->walbridge_host, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.host, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "port"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walbridge"))
                  {
                     if (as_int(value, &config->walbridge))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "user"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_USERNAME_LENGTH - 1)
                     {
                        max = MAX_USERNAME_LENGTH - 1;
                     }
                     memcpy(&srv.username, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "extra"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     int count = 0;
                     split_extra(value, srv.extra, &count);
                     srv.number_of_extra = count;
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "wal_slot"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.wal_slot, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "create_slot"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }

                     if (as_create_slot(value, &config->create_slot))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }

                     if (as_create_slot(value, &srv.create_slot))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "follow"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.follow, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&config->base_dir[0], value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "wal_shipping"))
               {
                  if (strcmp(section, "pgmoneta") && strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.wal_shipping[0], value, max);
                  }
               }
               else if (pgmoneta_compare_string(key, "hot_standby"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);

                     // comma separated paths
                     char* paths = NULL;
                     pgmoneta_copy_string(value, &paths);
                     char* token = strtok(paths, ",");
                     int count = 0;

                     while (token != NULL && count < NUMBER_OF_HOT_STANDBY)
                     {
                        char* path = pgmoneta_remove_whitespace(token);

                        max = strlen(path);
                        if (max > MAX_PATH - 1)
                        {
                           max = MAX_PATH - 1;
                        }
                        memcpy(&srv.hot_standby[count], path, max);
                        ++count;
                        free(path);

                        token = strtok(NULL, ",");
                     }
                     if (token != NULL)
                     {
                        warnx("Hot standby configuration for server '%s' contains more than %d directories. Only the first %d will be used.", section, NUMBER_OF_HOT_STANDBY, NUMBER_OF_HOT_STANDBY);
                     }
                     free(paths);
                     srv.number_of_hot_standbys = count;
                  }
               }
               else if (pgmoneta_compare_string(key, "hot_standby_overrides"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);

                     // comma separated paths
                     char* paths = NULL;
                     pgmoneta_copy_string(value, &paths);
                     char* token = strtok(paths, "|");
                     int count = 0;

                     while (token != NULL && count < NUMBER_OF_HOT_STANDBY)
                     {
                        char* override = pgmoneta_remove_whitespace(token);

                        max = strlen(override);
                        if (max > MAX_PATH - 1)
                        {
                           max = MAX_PATH - 1;
                        }
                        memcpy(&srv.hot_standby_overrides[count], override, max);
                        ++count;
                        free(override);

                        token = strtok(NULL, "|");
                     }
                     if (token != NULL)
                     {
                        warnx("Hot standby configuration for server '%s' contains more than %d directories. Only the first %d will be used.", section, NUMBER_OF_HOT_STANDBY, NUMBER_OF_HOT_STANDBY);
                     }
                     free(paths);
                  }
               }
               else if (pgmoneta_compare_string(key, "hot_standby_tablespaces"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);

                     // comma separated paths
                     char* paths = NULL;
                     pgmoneta_copy_string(value, &paths);
                     char* token = strtok(paths, "|");
                     int count = 0;

                     while (token != NULL && count < NUMBER_OF_HOT_STANDBY)
                     {
                        char* mapping = pgmoneta_remove_whitespace(token);

                        max = strlen(mapping);
                        if (max > MAX_PATH - 1)
                        {
                           max = MAX_PATH - 1;
                        }
                        memcpy(&srv.hot_standby_tablespaces[count], mapping, max);
                        ++count;
                        free(mapping);

                        token = strtok(NULL, "|");
                     }
                     if (token != NULL)
                     {
                        warnx("Hot standby configuration for server '%s' contains more than %d directories. Only the first %d will be used.", section, NUMBER_OF_HOT_STANDBY, NUMBER_OF_HOT_STANDBY);
                     }
                     free(paths);
                  }
               }
               else if (pgmoneta_compare_string(key, "progress"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (pgmoneta_compare_string(value, "on") || pgmoneta_compare_string(value, "true") || pgmoneta_compare_string(value, "1"))
                     {
                        config->progress = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (pgmoneta_compare_string(value, "on") || pgmoneta_compare_string(value, "true") || pgmoneta_compare_string(value, "1"))
                     {
                        srv.progress_enabled = 1;
                     }
                     else if (pgmoneta_compare_string(value, "off") || pgmoneta_compare_string(value, "false") || pgmoneta_compare_string(value, "0"))
                     {
                        srv.progress_enabled = 0;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->metrics))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "nagios"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->nagios))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "console"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->console))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics_cache_max_size"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bytes(value, &config->metrics_cache_max_size, 0))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics_cache_max_age"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_seconds(value, &config->metrics_cache_max_age, PGMONETA_TIME_DISABLED))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "management"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->management))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "tls"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->tls))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "tls_ca_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->tls_ca_file, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.tls_ca_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "tls_cert_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->tls_cert_file, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.tls_cert_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "tls_key_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->tls_key_file, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.tls_key_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics_cert_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->metrics_cert_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics_key_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->metrics_key_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "metrics_ca_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->metrics_ca_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "authentication_timeout"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_seconds(value, &config->authentication_timeout, PGMONETA_TIME_SEC(5)))
                     {
                        unknown = true;
                     }

                     if (pgmoneta_time_convert(config->authentication_timeout, FORMAT_TIME_S) < 1)
                     {
                        config->authentication_timeout = PGMONETA_TIME_SEC(5);
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "blocking_timeout"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_seconds(value, &config->blocking_timeout, PGMONETA_TIME_SEC(DEFAULT_BLOCKING_TIMEOUT)))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "pidfile"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->pidfile, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "update_process_title"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->update_process_title = as_update_process_title(value, UPDATE_PROCESS_TITLE_VERBOSE);
                  }
                  else
                  {
                     unknown = false;
                  }
               }
               else if (pgmoneta_compare_string(key, "workers"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->workers))
                     {
                        unknown = true;
                     }
                  }
                  if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.workers))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_type"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->common.log_type = as_logging_type(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_level"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->common.log_level = as_logging_level(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_path"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->common.log_path, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_rotation_size"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_logging_rotation_size(value, &config->common.log_rotation_size))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_rotation_age"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_seconds(value, &config->common.log_rotation_age, PGMONETA_TIME_DISABLED))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_line_prefix"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->common.log_line_prefix, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_mode"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->common.log_mode = as_logging_mode(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "unix_socket_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->common.unix_socket_dir, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "libev"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->libev, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "keep_alive"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->common.keep_alive))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "nodelay"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->common.nodelay))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "non_blocking"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->common.non_blocking))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "backlog"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->backlog))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "hugepage"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->hugepage = as_hugepage(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "direct_io"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->common.direct_io = as_direct_io(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "compression"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_compression(value, &config->compression_type))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "compression_level"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->compression_level))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "storage_engine"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->storage_engine = as_storage_engine(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_hostname"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->ssh_hostname, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_username"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->ssh_username, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&config->ssh_base_dir[0], value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_ciphers"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     char* ciphers = as_ciphers(value);

                     max = strlen(ciphers);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&config->ssh_ciphers[0], ciphers, max);

                     free(ciphers);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_public_key_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&config->ssh_public_key_file[0], value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_private_key_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&config->ssh_private_key_file[0], value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "ssh_port"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->ssh_port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_use_tls"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->s3.use_tls))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_bool(value, &srv.s3.use_tls))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_storage_class"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.storage_class, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.storage_class, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_port"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->s3.port))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.s3.port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_endpoint"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.endpoint, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.endpoint, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_region"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.region, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.region, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_access_key_id"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.access_key_id, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.access_key_id, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_secret_access_key"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.secret_access_key, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.secret_access_key, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_bucket"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->s3.bucket, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.s3.bucket, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "s3_base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->s3.base_dir, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(srv.s3.base_dir, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_storage_account"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->azure_storage_account, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_container"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->azure_container, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_shared_key"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->azure_shared_key, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->azure_base_dir, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_endpoint"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->azure_endpoint, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_port"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->azure_port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "azure_use_tls"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->azure_use_tls))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_use_tls"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->gcs.use_tls))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_bool(value, &srv.gcs.use_tls))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_port"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->gcs.port))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.gcs.port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_endpoint"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->gcs.endpoint, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.gcs.endpoint, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_bucket"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->gcs.bucket, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(srv.gcs.bucket, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->gcs.base_dir, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(srv.gcs.base_dir, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "gcs_credentials_file"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->gcs.credentials_file, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(srv.gcs.credentials_file, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "workspace"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->workspace, value, max);
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(&srv.workspace, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }

               else if (pgmoneta_compare_string(key, "retention"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     config->retention_days = -1;
                     config->retention_weeks = -1;
                     config->retention_months = -1;
                     config->retention_years = -1;
                     if (as_retention(value, &config->retention_days,
                                      &config->retention_weeks,
                                      &config->retention_months,
                                      &config->retention_years))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     srv.retention_days = -1;
                     srv.retention_weeks = -1;
                     srv.retention_months = -1;
                     srv.retention_years = -1;
                     if (as_retention(value, &srv.retention_days,
                                      &srv.retention_weeks,
                                      &srv.retention_months,
                                      &srv.retention_years))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "retention_interval"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->retention_interval))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "encryption"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_encryption_mode(value, &config->common.encryption) != 0)
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "max_rate"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->max_rate))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     if (as_int(value, &srv.max_rate))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "verification"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_seconds(value, &config->verification, PGMONETA_TIME_DISABLED))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "clustering"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_int(value, &config->clustering))
                     {
                        unknown = true;
                     }
                  }
                  else if (strlen(section) > 0)
                  {
                     if (as_clustering(value, &srv.clustering))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "clustering_id"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->clustering_id, value, max);
                     config->clustering_id[max] = '\0';
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "clustering_nodes"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_VALUE - 1)
                     {
                        max = MAX_VALUE - 1;
                     }
                     memcpy(config->clustering_nodes, value, max);
                     config->clustering_nodes[max] = '\0';
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "clustering_base_dir"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        max = MAX_PATH - 1;
                     }
                     memcpy(config->clustering_base_dir, value, max);
                     config->clustering_base_dir[max] = '\0';
                  }
                  else
                  {
                     unknown = true;
                  }
               }
#ifdef DEBUG
               else if (pgmoneta_compare_string(key, "link"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta"))
                  {
                     if (as_bool(value, &config->link))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
#endif
               else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_SOURCE_PASSWORD))
               {
                  if (pgmoneta_compare_string(section, "muse"))
                  {
                     max = strlen(value);
                     if (max > MAX_PASSWORD_LENGTH - 1)
                     {
                        warnx("Cipher length of %d exceeds %d", (int)max, MAX_PASSWORD_LENGTH);
                        unknown = true;
                     }
                     else
                     {
                        memcpy(config->muse.source_password, value, max);
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_SOURCE_DATA_DIR))
               {
                  if (pgmoneta_compare_string(section, "muse"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        warnx("Base directory length of %d exceeds %d", (int)max, MAX_PATH);
                        unknown = true;
                     }
                     else
                     {
                        memcpy(config->muse.source_data_dir, value, max);
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_SOURCE_WAL_DIR))
               {
                  if (pgmoneta_compare_string(section, "muse"))
                  {
                     max = strlen(value);
                     if (max > MAX_PATH - 1)
                     {
                        warnx("Base directory length of %d exceeds %d", (int)max, MAX_PATH);
                        unknown = true;
                     }
                     else
                     {
                        memcpy(config->muse.source_wal_dir, value, max);
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_SOURCE_TOOL))
               {
                  if (pgmoneta_compare_string(section, "muse"))
                  {
                     if (pgmoneta_compare_string(value, "pgbackrest"))
                     {
                        config->muse.source_tool = TOOL_PGBACKREST;
                     }
                     else
                     {
                        warnx("Unknown source tool: %s, support \"pgbackrest\"", value);
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else
               {
                  unknown = true;
               }

               if (unknown)
               {
                  warnx("Unknown: Section=%s, Key=%s, Value=%s", strlen(section) > 0 ? section : "<unknown>", key, value);
               }

               free(key);
               free(value);
               key = NULL;
               value = NULL;
            }
            else
            {
               warnx("Unknown: Section=%s, Line=%s", strlen(section) > 0 ? section : "<unknown>", line);

               free(key);
               free(value);
               key = NULL;
               value = NULL;
            }
         }
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   if (strlen(srv.name) > 0)
   {
      memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
   }

   config->common.number_of_servers = idx_server;

   fclose(file);

   return 0;
}

/**
 *
 */
int
pgmoneta_validate_main_configuration(void* shm)
{
   char* buf = NULL;
   char jobs_dir[MAX_PATH + sizeof(JOBS_DIR) + 1];
   bool found = false;
   struct stat st;
   struct main_configuration* config;

   config = (struct main_configuration*)shm;

   if (strlen(config->host) == 0)
   {
      pgmoneta_log_fatal("No host defined");
      return 1;
   }

   if (strlen(config->common.unix_socket_dir) == 0)
   {
      pgmoneta_log_fatal("No unix_socket_dir defined");
      return 1;
   }

   if (stat(config->common.unix_socket_dir, &st) == 0 && S_ISDIR(st.st_mode))
   {
      /* Ok */
   }
   else
   {
      pgmoneta_log_fatal("unix_socket_dir is not a directory (%s)", config->common.unix_socket_dir);
      return 1;
   }

   if (strlen(config->base_dir) == 0)
   {
      pgmoneta_log_fatal("No base directory defined");
      return 1;
   }

   if (stat(config->base_dir, &st) == 0 && S_ISDIR(st.st_mode))
   {
      /* Ok */
   }
   else
   {
      if (!pgmoneta_exists(config->base_dir))
      {
         if (pgmoneta_mkdir(config->base_dir))
         {
            pgmoneta_log_fatal("Can not create %s", config->base_dir);
            return 1;
         }
      }
      else
      {
         pgmoneta_log_fatal("base_dir is not a directory (%s)", config->base_dir);
         return 1;
      }
   }

   if (config->retention_years != -1 && config->retention_years < 1)
   {
      pgmoneta_log_fatal("%d is an invalid year configuration", config->retention_years);
      return 1;
   }
   if (config->retention_months != -1)
   {
      if (config->retention_years != -1)
      {
         if (config->retention_months < 1 || config->retention_months > 12)
         {
            pgmoneta_log_fatal("%d is an invalid month configuration", config->retention_months);
            return 1;
         }
      }
      else if (config->retention_months < 1)
      {
         pgmoneta_log_fatal("%d is an invalid month configuration", config->retention_months);
         return 1;
      }
   }

   if (config->retention_weeks != -1)
   {
      if (config->retention_months != -1)
      {
         if (config->retention_weeks < 1 || config->retention_weeks > 4)
         {
            pgmoneta_log_fatal("%d is an invalid week configuration", config->retention_weeks);
            return 1;
         }
      }
      else if (config->retention_weeks < 1)
      {
         pgmoneta_log_fatal("%d is an invalid week configuration", config->retention_weeks);
         return 1;
      }
   }
   if (config->retention_days < 1)
   {
      pgmoneta_log_fatal("retention days should be at least 1");
      return 1;
   }
   if (config->retention_interval < 1)
   {
      pgmoneta_log_fatal("retention interval should be at least 1");
      return 1;
   }

   if (config->backlog < 16)
   {
      config->backlog = 16;
   }

   if (config->common.number_of_servers <= 0)
   {
      pgmoneta_log_fatal("No servers defined");
      return 1;
   }

   if (config->common.encryption != ENCRYPTION_NONE &&
       config->common.encryption != ENCRYPTION_AES_256_GCM &&
       config->common.encryption != ENCRYPTION_AES_192_GCM &&
       config->common.encryption != ENCRYPTION_AES_128_GCM)
   {
      pgmoneta_log_fatal("Invalid encryption mode: %d", config->common.encryption);
      return 1;
   }

   pgmoneta_compression_get_level(config->compression_type, &config->compression_level);

   if (config->workers < 0)
   {
      config->workers = 0;
   }

   if (strlen(config->metrics_cert_file) > 0)
   {
      if (!pgmoneta_exists(config->metrics_cert_file))
      {
         pgmoneta_log_error("metrics cert file does not exist, falling back to plain HTTP");
         memset(config->metrics_cert_file, 0, sizeof(config->metrics_cert_file));
         memset(config->metrics_key_file, 0, sizeof(config->metrics_key_file));
         memset(config->metrics_ca_file, 0, sizeof(config->metrics_ca_file));
      }
   }

   if (strlen(config->metrics_key_file) > 0)
   {
      if (!pgmoneta_exists(config->metrics_key_file))
      {
         pgmoneta_log_error("metrics key file does not exist, falling back to plain HTTP");
         memset(config->metrics_cert_file, 0, sizeof(config->metrics_cert_file));
         memset(config->metrics_key_file, 0, sizeof(config->metrics_key_file));
         memset(config->metrics_ca_file, 0, sizeof(config->metrics_ca_file));
      }
   }

   if (strlen(config->metrics_ca_file) > 0)
   {
      if (!pgmoneta_exists(config->metrics_ca_file))
      {
         pgmoneta_log_error("metrics ca file does not exist, falling back to plain HTTP");
         memset(config->metrics_cert_file, 0, sizeof(config->metrics_cert_file));
         memset(config->metrics_key_file, 0, sizeof(config->metrics_key_file));
         memset(config->metrics_ca_file, 0, sizeof(config->metrics_ca_file));
      }
   }

   if (config->storage_engine & STORAGE_ENGINE_SSH)
   {
      if (!strlen(config->ssh_base_dir))
      {
         pgmoneta_log_fatal("ssh_base_dir is not specified");
         return 1;
      }

      if (!strlen(config->ssh_public_key_file))
      {
         pgmoneta_log_debug("ssh_public_key_file is not specified, falling back to '${HOME}/.ssh/id_rsa.pub");
         if (pgmoneta_resolve_path("$HOME/.ssh/id_rsa.pub", &buf))
         {
            pgmoneta_log_fatal("Failed to resolve ~/.ssh/id_rsa.pub");
            return 1;
         }
         else
         {
            memcpy(config->ssh_public_key_file, buf, strlen(buf));
            free(buf);
            buf = NULL;
         }
      }

      if (!strlen(config->ssh_private_key_file))
      {
         pgmoneta_log_debug("ssh_private_key_file is not specified, falling back to '${HOME}/.ssh/id_rsa");
         if (pgmoneta_resolve_path("$HOME/.ssh/id_rsa", &buf))
         {
            pgmoneta_log_fatal("Failed to resolve ~/.ssh/id_rsa");
            return 1;
         }
         else
         {
            memcpy(config->ssh_private_key_file, buf, strlen(buf));
            free(buf);
            buf = NULL;
         }
      }

      if (!pgmoneta_exists(config->ssh_public_key_file))
      {
         pgmoneta_log_fatal("ssh_public_key_file does not exist: %s", config->ssh_public_key_file);
         return 1;
      }
      if (!pgmoneta_exists(config->ssh_private_key_file))
      {
         pgmoneta_log_fatal("ssh_private_key_file does not exist: %s", config->ssh_private_key_file);
         return 1;
      }
   }

   if (config->clustering > 0 && strlen(config->clustering_id) == 0)
   {
      pgmoneta_log_fatal("clustering_id need to be defined");
      return 1;
   }

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      if (pgmoneta_compare_string(config->common.servers[i].name, "pgmoneta"))
      {
         pgmoneta_log_fatal("pgmoneta is a reserved word for a host");
         return 1;
      }

      if (pgmoneta_compare_string(config->common.servers[i].name, "all"))
      {
         pgmoneta_log_fatal("all is a reserved word for a host");
         return 1;
      }

      if (pgmoneta_compare_string(config->common.servers[i].name, JOBS_DIR))
      {
         pgmoneta_log_fatal("'%s' is a reserved word for jobs directory", JOBS_DIR);
         return 1;
      }

      if (config->clustering > 0 &&
          strlen(config->clustering_base_dir) == 0 &&
          pgmoneta_compare_string(config->common.servers[i].name, "clustering"))
      {
         pgmoneta_log_fatal("clustering is a reserved word for a host");
         return 1;
      }

      if (strlen(config->common.servers[i].host) == 0)
      {
         pgmoneta_log_fatal("No host defined for %s", config->common.servers[i].name);
         return 1;
      }

      if (config->common.servers[i].port == 0)
      {
         pgmoneta_log_fatal("No port defined for %s", config->common.servers[i].name);
         return 1;
      }

      if (strlen(config->common.servers[i].username) == 0)
      {
         pgmoneta_log_fatal("No user defined for %s", config->common.servers[i].name);
         return 1;
      }

      if (strlen(config->common.servers[i].wal_slot) == 0)
      {
         pgmoneta_log_fatal("No WAL slot defined for %s", config->common.servers[i].name);
         return 1;
      }

      if (strlen(config->common.servers[i].follow) > 0)
      {
         found = false;
         for (int j = 0; !found && j < config->common.number_of_servers; j++)
         {
            if (pgmoneta_compare_string(config->common.servers[i].follow, config->common.servers[j].name))
            {
               found = true;
            }
         }

         if (!found)
         {
            pgmoneta_log_fatal("Invalid follow value for %s", config->common.servers[i].name);
            return 1;
         }
      }

      if (config->common.servers[i].workers < -1)
      {
         config->common.servers[i].workers = -1;
      }

      if (config->common.servers[i].max_rate < -1)
      {
         config->common.servers[i].max_rate = -1;
      }
   }

   if (pgmoneta_time_convert(config->verification, FORMAT_TIME_S) < 0)
   {
      pgmoneta_log_fatal("verification cannot be less than 0");
      return 1;
   }

   /* Create jobs directory for async */
   pgmoneta_snprintf(jobs_dir, sizeof(jobs_dir), "%s/%s", config->base_dir, JOBS_DIR);
   if (pgmoneta_mkdir(jobs_dir))
   {
      pgmoneta_log_fatal("Can not create %s", jobs_dir);
      return 1;
   }

   return 0;
}

int
pgmoneta_init_cli_configuration(void* shmem)
{
   struct cli_configuration* config;

   config = (struct cli_configuration*)shmem;

   config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_INFO;
   config->common.log_mode = PGMONETA_LOGGING_MODE_APPEND;
   atomic_init(&config->common.log_lock, STATE_FREE);

   config->compression = MANAGEMENT_COMPRESSION_UNKNOWN;
   config->encryption = MANAGEMENT_ENCRYPTION_UNKNOWN;

   config->output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;

   config->port = 0;

   return 0;
}

int
pgmoneta_read_cli_configuration(void* shmem, char* filename)
{
   FILE* file;
   char line[LINE_LENGTH];
   char* trimmed_line = NULL;
   char* key = NULL;
   char* value = NULL;
   size_t max;
   struct cli_configuration* config;

   file = fopen(filename, "r");

   if (!file)
   {
      return 1;
   }

   config = (struct cli_configuration*)shmem;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            free(trimmed_line);
            trimmed_line = NULL;
            continue;
         }

         /* Skip section markers */
         if (trimmed_line[0] == '[')
         {
            free(trimmed_line);
            trimmed_line = NULL;
            continue;
         }

         /* Extract and process all key-value pairs */
         if (pgmoneta_starts_with(trimmed_line, CONFIGURATION_ARGUMENT_LOG_PATH) ||
             pgmoneta_starts_with(trimmed_line, CONFIGURATION_ARGUMENT_UNIX_SOCKET_DIR))
         {
            extract_syskey_value(trimmed_line, &key, &value);
         }
         else
         {
            extract_key_value(trimmed_line, &key, &value);
         }

         if (key && value)
         {
            if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_HOST))
            {
               max = strlen(value);
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(config->host, value, max);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_PORT))
            {
               as_int(value, &config->port);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_LOG_TYPE))
            {
               config->common.log_type = as_logging_type(value);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_LOG_LEVEL))
            {
               config->common.log_level = as_logging_level(value);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_LOG_PATH))
            {
               max = strlen(value);
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(config->common.log_path, value, max);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_LOG_MODE))
            {
               config->common.log_mode = as_logging_mode(value);
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_UNIX_SOCKET_DIR))
            {
               max = strlen(value);
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(config->common.unix_socket_dir, value, max);
            }
            else if (pgmoneta_compare_string(key, MANAGEMENT_ARGUMENT_OUTPUT))
            {
               int out = as_output_format(value);
               if (out != -1)
               {
                  config->output_format = out;
               }
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_COMPRESSION))
            {
               if (as_management_compression(value, &config->compression))
               {
                  warnx("Unknown management compression mode: %s", value);
               }
            }
            else if (pgmoneta_compare_string(key, CONFIGURATION_ARGUMENT_ENCRYPTION))
            {
               if (as_management_encryption(value, &config->encryption))
               {
                  warnx("Unknown management encryption mode: %s", value);
               }
            }
            else
            {
               /* Ignore unknown keys in cli.conf */
            }

            free(key);
            free(value);
            key = NULL;
            value = NULL;
         }
         else
         {
            warnx("Unknown line format: %s", line);
         }
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   fclose(file);

   return 0;
}

int
pgmoneta_validate_cli_configuration(void* shmem)
{
   struct cli_configuration* config;

   config = (struct cli_configuration*)shmem;

   if (config->port < 0)
   {
      config->port = 0;
   }

   if (config->output_format != MANAGEMENT_OUTPUT_FORMAT_TEXT &&
       config->output_format != MANAGEMENT_OUTPUT_FORMAT_JSON &&
       config->output_format != MANAGEMENT_OUTPUT_FORMAT_RAW)
   {
      config->output_format = MANAGEMENT_OUTPUT_FORMAT_TEXT;
   }

   switch (config->compression)
   {
      case MANAGEMENT_COMPRESSION_GZIP:
      case MANAGEMENT_COMPRESSION_ZSTD:
      case MANAGEMENT_COMPRESSION_LZ4:
      case MANAGEMENT_COMPRESSION_BZIP2:
      case MANAGEMENT_COMPRESSION_NONE:
         break;
      default:
         config->compression = MANAGEMENT_COMPRESSION_NONE;
   }

   switch (config->encryption)
   {
      case MANAGEMENT_ENCRYPTION_NONE:
      case MANAGEMENT_ENCRYPTION_AES256_GCM:
      case MANAGEMENT_ENCRYPTION_AES192_GCM:
      case MANAGEMENT_ENCRYPTION_AES128_GCM:
         break;
      default:
         config->encryption = MANAGEMENT_ENCRYPTION_NONE;
   }

   return 0;
}

void
pgmoneta_validate_muse_configuration(void)
{
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;
   if (strlen(config->muse.source_data_dir) == 0 || !pgmoneta_exists(config->muse.source_data_dir) || !pgmoneta_is_directory(config->muse.source_data_dir))
   {
      errx(1, "Unable to find source data directory %s", config->muse.source_data_dir);
   }
   if (strlen(config->muse.source_wal_dir) == 0 || !pgmoneta_exists(config->muse.source_wal_dir) || !pgmoneta_is_directory(config->muse.source_wal_dir))
   {
      errx(1, "Unable to find source WAL directory %s", config->muse.source_wal_dir);
   }
   if (COMPRESSION_IS_SERVER(config->compression_type))
   {
      errx(1, "Server side compression is not supported during migration");
   }
   if (config->muse.source_tool == 0)
   {
      errx(1, "Source backup tool must be specified");
   }
   if (pgmoneta_starts_with(config->base_dir, config->muse.source_data_dir))
   {
      errx(1, "Target base directory cannot be sub-directory of source data repository");
   }
   if (pgmoneta_starts_with(config->base_dir, config->muse.source_wal_dir))
   {
      errx(1, "Target base directory cannot be sub-directory of source WAL repository");
   }
}

int
pgmoneta_init_walinfo_configuration(void* shmem)
{
   struct walinfo_configuration* config;

   config = (struct walinfo_configuration*)shmem;

   config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_INFO;
   config->common.log_mode = PGMONETA_LOGGING_MODE_APPEND;
   atomic_init(&config->common.log_lock, STATE_FREE);

   config->common.encryption = ENCRYPTION_AES_256_GCM;

   return 0;
}

int
pgmoneta_read_walinfo_configuration(void* shmem, char* filename)
{
   FILE* file;
   char section[LINE_LENGTH];
   char line[LINE_LENGTH];
   char* trimmed_line = NULL;
   char* key = NULL;
   char* value = NULL;
   char* ptr = NULL;
   size_t max;
   struct walinfo_configuration* config;
   int idx_server = 0;
   struct server srv = {0};

   file = fopen(filename, "r");

   if (!file)
   {
      return 1;
   }

   memset(&section, 0, LINE_LENGTH);
   config = (struct walinfo_configuration*)shmem;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            goto error;
         }

         if (trimmed_line[0] == '[')
         {
            ptr = strchr(trimmed_line, ']');
            if (ptr)
            {
               memset(&section, 0, LINE_LENGTH);
               max = ptr - trimmed_line - 1;
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(&section, trimmed_line + 1, max);
               if (strcmp(section, "pgmoneta-walinfo"))
               {
                  if (idx_server == 1)
                  {
                     memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
                  }
                  else if (idx_server > 1)
                  {
                     warnx("Maximum number of servers exceeded");
                  }

                  memset(&srv, 0, sizeof(struct server));
                  memcpy(&srv.name, &section, strlen(section));
                  idx_server++;
               }
            }
         }
         else
         {
            if (pgmoneta_starts_with(trimmed_line, "log_path"))
            {
               extract_syskey_value(trimmed_line, &key, &value);
            }
            else
            {
               extract_key_value(trimmed_line, &key, &value);
            }

            if (key && value)
            {
               bool unknown = false;

               /* printf("|%s|%s|\n", key, value); */

               if (pgmoneta_compare_string(key, "host"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.host, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "port"))
               {
                  if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "user"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_USERNAME_LENGTH - 1)
                     {
                        max = MAX_USERNAME_LENGTH - 1;
                     }
                     memcpy(&srv.username, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_type"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walinfo"))
                  {
                     config->common.log_type = as_logging_type(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_level"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walinfo"))
                  {
                     config->common.log_level = as_logging_level(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_path"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walinfo"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->common.log_path, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "encryption"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walinfo"))
                  {
                     if (as_encryption_mode(value, &config->common.encryption) != 0)
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else
               {
                  unknown = true;
               }

               if (unknown)
               {
                  warnx("Unknown: Section=%s, Key=%s, Value=%s", strlen(section) > 0 ? section : "<unknown>", key, value);
               }

               free(key);
               free(value);
               key = NULL;
               value = NULL;
            }
            else
            {
               warnx("Unknown: Section=%s, Line=%s", strlen(section) > 0 ? section : "<unknown>", line);
            }
         }
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   if (strlen(srv.name) > 0)
   {
      memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
   }

   config->common.number_of_servers = idx_server;

   fclose(file);

   return 0;

error:

   free(trimmed_line);
   trimmed_line = NULL;
   if (file)
   {
      fclose(file);
   }

   return 1;
}

int
pgmoneta_validate_walinfo_configuration(void)
{
   /**
    * Currently this function is useless because
    * pgmoneta_walinfo.conf has the minimum number
    * of options to make the tool run so no need
    * for any validation.
    */
   return 0;
}

int
pgmoneta_init_walfilter_configuration(void* shmem)
{
   struct walfilter_configuration* config;

   config = (struct walfilter_configuration*)shmem;

   config->common.log_type = PGMONETA_LOGGING_TYPE_CONSOLE;
   config->common.log_level = PGMONETA_LOGGING_LEVEL_INFO;
   config->common.log_mode = PGMONETA_LOGGING_MODE_APPEND;
   atomic_init(&config->common.log_lock, STATE_FREE);

   config->common.encryption = ENCRYPTION_NONE;

   return 0;
}

int
pgmoneta_read_walfilter_configuration(void* shmem, char* filename)
{
   FILE* file;
   char section[LINE_LENGTH];
   char line[LINE_LENGTH];
   char* trimmed_line = NULL;
   char* key = NULL;
   char* value = NULL;
   char* ptr = NULL;
   size_t max;
   struct walfilter_configuration* config;
   int idx_server = 0;
   struct server srv = {0};

   file = fopen(filename, "r");

   if (!file)
   {
      return 1;
   }

   memset(&section, 0, LINE_LENGTH);
   config = (struct walfilter_configuration*)shmem;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            goto error;
         }

         if (trimmed_line[0] == '[')
         {
            ptr = strchr(trimmed_line, ']');
            if (ptr)
            {
               memset(&section, 0, LINE_LENGTH);
               max = ptr - trimmed_line - 1;
               if (max > MISC_LENGTH - 1)
               {
                  max = MISC_LENGTH - 1;
               }
               memcpy(&section, trimmed_line + 1, max);
               if (strcmp(section, "pgmoneta-walfilter"))
               {
                  if (idx_server == 1)
                  {
                     memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
                  }
                  else if (idx_server > 1)
                  {
                     warnx("Maximum number of servers exceeded");
                  }

                  memset(&srv, 0, sizeof(struct server));
                  memcpy(&srv.name, &section, strlen(section));
                  idx_server++;
               }
            }
         }
         else
         {
            if (pgmoneta_starts_with(trimmed_line, "log_path"))
            {
               extract_syskey_value(trimmed_line, &key, &value);
            }
            else
            {
               extract_key_value(trimmed_line, &key, &value);
            }

            if (key && value)
            {
               bool unknown = false;

               /* printf("|%s|%s|\n", key, value); */

               if (pgmoneta_compare_string(key, "host"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.host, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "port"))
               {
                  if (strlen(section) > 0)
                  {
                     if (as_int(value, &srv.port))
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "user"))
               {
                  if (strlen(section) > 0)
                  {
                     max = strlen(section);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(&srv.name, section, max);
                     max = strlen(value);
                     if (max > MAX_USERNAME_LENGTH - 1)
                     {
                        max = MAX_USERNAME_LENGTH - 1;
                     }
                     memcpy(&srv.username, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_type"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walfilter"))
                  {
                     config->common.log_type = as_logging_type(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_level"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walfilter"))
                  {
                     config->common.log_level = as_logging_level(value);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "log_path"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walfilter"))
                  {
                     max = strlen(value);
                     if (max > MISC_LENGTH - 1)
                     {
                        max = MISC_LENGTH - 1;
                     }
                     memcpy(config->common.log_path, value, max);
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else if (pgmoneta_compare_string(key, "encryption"))
               {
                  if (pgmoneta_compare_string(section, "pgmoneta-walfilter"))
                  {
                     if (as_encryption_mode(value, &config->common.encryption) != 0)
                     {
                        unknown = true;
                     }
                  }
                  else
                  {
                     unknown = true;
                  }
               }
               else
               {
                  unknown = true;
               }

               if (unknown)
               {
                  warnx("Unknown: Section=%s, Key=%s, Value=%s", strlen(section) > 0 ? section : "<unknown>", key, value);
               }

               free(key);
               free(value);
               key = NULL;
               value = NULL;
            }
            else
            {
               warnx("Unknown: Section=%s, Line=%s", strlen(section) > 0 ? section : "<unknown>", line);
            }
         }
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   if (strlen(srv.name) > 0)
   {
      memcpy(&(config->common.servers[idx_server - 1]), &srv, sizeof(struct server));
   }

   config->common.number_of_servers = idx_server;

   fclose(file);

   return 0;

error:

   free(trimmed_line);
   trimmed_line = NULL;
   if (file)
   {
      fclose(file);
   }

   return 1;
}

int
pgmoneta_validate_walfilter_configuration(void)
{
   /**
    * Currently this function is useless because
    * pgmoneta_walfilter.conf has the minimum number
    * of options to make the tool run so no need
    * for any validation.
    */
   return 0;
}

/**
 *
 */
int
pgmoneta_read_users_configuration(void* shm, char* filename)
{
   FILE* file;
   char line[MAX_USER_LINE_LENGTH];
   char* trimmed_line = NULL;
   int index;
   char* master_key = NULL;
   char* username = NULL;
   char* password = NULL;
   char* decoded = NULL;
   size_t decoded_length = 0;
   char* ptr = NULL;
   struct main_configuration* config;

   file = fopen(filename, "r");

   if (!file)
   {
      goto error;
   }
   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;
   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      goto masterkey;
   }

   if (master_salt != NULL)
   {
      if (master_salt_length == PBKDF2_SALT_LENGTH)
      {
         pgmoneta_set_master_salt(master_salt);
      }
      else
      {
         pgmoneta_log_error("Invalid master salt length");
      }
      free(master_salt);
   }

   index = 0;
   config = (struct main_configuration*)shm;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            goto error;
         }

         ptr = strtok(trimmed_line, ":");

         username = ptr;

         ptr = strtok(NULL, ":");

         if (ptr == NULL)
         {
            goto error;
         }

         if (pgmoneta_base64_decode(ptr, strlen(ptr), (void**)&decoded, &decoded_length))
         {
            goto error;
         }

         if (pgmoneta_decrypt(decoded, decoded_length, master_key, master_key_length, &password, ENCRYPTION_AES_256_GCM))
         {
            goto error;
         }

         // Validate password is valid UTF-8
         if (!pgmoneta_utf8_valid((unsigned char*)password, strlen(password)))
         {
            printf("pgmoneta: Invalid USER entry: invalid UTF-8 password for user '%s'\n", username);
            printf("%s\n", line);
            free(password);
            free(decoded);
            password = NULL;
            decoded = NULL;
            continue;
         }

         if (strlen(username) < MAX_USERNAME_LENGTH &&
             strlen(password) < MAX_PASSWORD_LENGTH)
         {
            memcpy(&config->common.users[index].username, username, strlen(username));
            memcpy(&config->common.users[index].password, password, strlen(password));
         }
         else
         {
            if (strlen(password) >= MAX_PASSWORD_LENGTH)
            {
               pgmoneta_log_warn("Password too long for user '%s' (%zu bytes, max %d)", username, strlen(password), MAX_PASSWORD_LENGTH - 1);
            }
            printf("pgmoneta: Invalid USER entry\n");
            printf("%s\n", line);
         }

         free(password);
         free(decoded);

         password = NULL;
         decoded = NULL;

         index++;
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   config->common.number_of_users = index;

   if (config->common.number_of_users > NUMBER_OF_USERS)
   {
      goto above;
   }

   free(master_key);

   fclose(file);

   return 0;

error:

   free(trimmed_line);
   trimmed_line = NULL;
   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 1;

masterkey:

   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 2;

above:

   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 3;
}

/**
 *
 */
int
pgmoneta_validate_users_configuration(void* shm)
{
   struct main_configuration* config;

   config = (struct main_configuration*)shm;

   if (config->common.number_of_users <= 0)
   {
      pgmoneta_log_fatal("No users defined");
      return 1;
   }

   for (int i = 0; i < config->common.number_of_servers; i++)
   {
      bool found = false;

      for (int j = 0; !found && j < config->common.number_of_users; j++)
      {
         if (pgmoneta_compare_string(config->common.servers[i].username, config->common.users[j].username))
         {
            found = true;
         }
      }

      if (!found)
      {
         pgmoneta_log_fatal("Unknown user (\'%s\') defined for %s", config->common.servers[i].username, config->common.servers[i].name);
         return 1;
      }
   }

   return 0;
}

/**
 *
 */
int
pgmoneta_read_admins_configuration(void* shm, char* filename)
{
   FILE* file;
   char line[MAX_USER_LINE_LENGTH];
   char* trimmed_line = NULL;
   int index;
   char* master_key = NULL;
   char* username = NULL;
   char* password = NULL;
   char* decoded = NULL;
   size_t decoded_length = 0;
   char* ptr = NULL;
   struct main_configuration* config;

   file = fopen(filename, "r");

   if (!file)
   {
      goto error;
   }

   size_t master_key_length = 0;
   unsigned char* master_salt = NULL;
   size_t master_salt_length = 0;

   if (pgmoneta_get_master_key(&master_key, &master_key_length, &master_salt, &master_salt_length))
   {
      goto masterkey;
   }

   if (master_salt != NULL)
   {
      if (master_salt_length == PBKDF2_SALT_LENGTH)
      {
         pgmoneta_set_master_salt(master_salt);
      }
      else
      {
         pgmoneta_log_error("Invalid master salt length");
      }
      free(master_salt);
   }

   index = 0;
   config = (struct main_configuration*)shm;

   while (fgets(line, sizeof(line), file))
   {
      if (!is_empty_string(line))
      {
         if (!remove_leading_whitespace_and_comments(line, &trimmed_line))
         {
            if (is_empty_string(trimmed_line))
            {
               free(trimmed_line);
               trimmed_line = NULL;
               continue;
            }
         }
         else
         {
            goto error;
         }

         ptr = strtok(trimmed_line, ":");

         username = ptr;

         ptr = strtok(NULL, ":");

         if (ptr == NULL)
         {
            goto error;
         }

         if (pgmoneta_base64_decode(ptr, strlen(ptr), (void**)&decoded, &decoded_length))
         {
            goto error;
         }

         if (pgmoneta_decrypt(decoded, decoded_length, master_key, master_key_length, &password, ENCRYPTION_AES_256_GCM))
         {
            goto error;
         }

         // Validate password is valid UTF-8
         if (!pgmoneta_utf8_valid((unsigned char*)password, strlen(password)))
         {
            printf("pgmoneta: Invalid ADMIN entry: invalid UTF-8 password for user '%s'\n", username);
            printf("%s\n", line);
            free(password);
            free(decoded);
            password = NULL;
            decoded = NULL;
            continue;
         }

         if (strlen(username) < MAX_USERNAME_LENGTH &&
             strlen(password) < MAX_PASSWORD_LENGTH)
         {
            memcpy(&config->common.admins[index].username, username, strlen(username));
            memcpy(&config->common.admins[index].password, password, strlen(password));
         }
         else
         {
            if (strlen(password) >= MAX_PASSWORD_LENGTH)
            {
               pgmoneta_log_warn("Password too long for user '%s' (%zu bytes, max %d)", username, strlen(password), MAX_PASSWORD_LENGTH - 1);
            }
            printf("pgmoneta: Invalid ADMIN entry\n");
            printf("%s\n", line);
         }

         free(password);
         free(decoded);

         password = NULL;
         decoded = NULL;

         index++;
      }
      free(trimmed_line);
      trimmed_line = NULL;
   }

   config->common.number_of_admins = index;

   if (config->common.number_of_admins > NUMBER_OF_ADMINS)
   {
      goto above;
   }

   free(master_key);

   fclose(file);

   return 0;

error:

   free(trimmed_line);
   trimmed_line = NULL;
   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 1;

masterkey:

   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 2;

above:

   free(master_key);
   free(password);
   free(decoded);

   if (file)
   {
      fclose(file);
   }

   return 3;
}

/**
 *
 */
int
pgmoneta_validate_admins_configuration(void* shm)
{
   struct main_configuration* config;

   config = (struct main_configuration*)shm;

   if (config->management > 0 && config->common.number_of_admins == 0)
   {
      pgmoneta_log_warn("Remote management enabled, but no admins are defined");
   }
   else if (config->management == 0 && config->common.number_of_admins > 0)
   {
      pgmoneta_log_warn("Remote management disabled, but admins are defined");
   }

   return 0;
}

int
pgmoneta_reload_configuration(bool* restart)
{
   size_t reload_size;
   struct main_configuration* reload = NULL;
   struct main_configuration* config;

   config = (struct main_configuration*)shmem;

   *restart = false;

   pgmoneta_log_trace("Configuration: %s", config->common.configuration_path);
   pgmoneta_log_trace("Users: %s", config->common.users_path);
   pgmoneta_log_trace("Admins: %s", config->common.admins_path);

   reload_size = sizeof(struct main_configuration);

   if (pgmoneta_create_shared_memory(reload_size, HUGEPAGE_OFF, (void**)&reload))
   {
      goto error;
   }

   pgmoneta_init_main_configuration((void*)reload);

   if (pgmoneta_read_main_configuration((void*)reload, config->common.configuration_path))
   {
      goto error;
   }

   if (pgmoneta_read_users_configuration((void*)reload, config->common.users_path))
   {
      goto error;
   }

   if (strlen(config->common.admins_path) > 0)
   {
      if (pgmoneta_read_admins_configuration((void*)reload, config->common.admins_path))
      {
         goto error;
      }
   }

   if (pgmoneta_validate_main_configuration(reload))
   {
      goto error;
   }

   if (pgmoneta_validate_users_configuration(reload))
   {
      goto error;
   }

   if (strlen(config->common.admins_path) > 0)
   {
      if (pgmoneta_validate_admins_configuration(reload))
      {
         goto error;
      }
   }

   *restart = transfer_configuration(config, reload);

   pgmoneta_destroy_shared_memory((void*)reload, reload_size);

   pgmoneta_log_debug("Reload: Success");

   return 0;

error:
   *restart = true;

   if (reload != NULL)
   {
      pgmoneta_destroy_shared_memory((void*)reload, reload_size);
   }

   pgmoneta_log_debug("Reload: Failure");

   return 1;
}

static int
to_compression(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (COMPRESSION_ALGORITHM(value))
   {
      case COMPRESSION_ALG_GZIP:
         snprintf(where, MISC_LENGTH, "%s", "gzip");
         break;
      case COMPRESSION_ALG_ZSTD:
         snprintf(where, MISC_LENGTH, "%s", "zstd");
         break;
      case COMPRESSION_ALG_LZ4:
         snprintf(where, MISC_LENGTH, "%s", "lz4");
         break;
      case COMPRESSION_ALG_BZIP2:
         snprintf(where, MISC_LENGTH, "%s", "bzip2");
         break;
      case COMPRESSION_ALG_NONE:
         snprintf(where, MISC_LENGTH, "%s", "none");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_encryption(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case ENCRYPTION_AES_256_GCM:
         snprintf(where, MISC_LENGTH, "%s", "aes-256-gcm");
         break;
      case ENCRYPTION_AES_192_GCM:
         snprintf(where, MISC_LENGTH, "%s", "aes-192-gcm");
         break;
      case ENCRYPTION_AES_128_GCM:
         snprintf(where, MISC_LENGTH, "%s", "aes-128-gcm");
         break;
      case ENCRYPTION_NONE:
         snprintf(where, MISC_LENGTH, "%s", "none");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_storage_engine(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   char* result = NULL;
   if (value & STORAGE_ENGINE_LOCAL)
   {
      result = pgmoneta_append(result, "local");
   }
   if (value & STORAGE_ENGINE_SSH)
   {
      if (result)
      {
         result = pgmoneta_append(result, "|");
      }
      result = pgmoneta_append(result, "ssh");
   }
   if (value & STORAGE_ENGINE_S3)
   {
      if (result)
      {
         result = pgmoneta_append(result, "|");
      }
      result = pgmoneta_append(result, "s3");
   }
   if (value & STORAGE_ENGINE_AZURE)
   {
      if (result)
      {
         result = pgmoneta_append(result, "|");
      }
      result = pgmoneta_append(result, "azure");
   }
   if (value & STORAGE_ENGINE_GCS)
   {
      if (result)
      {
         result = pgmoneta_append(result, "|");
      }
      result = pgmoneta_append(result, "gcs");
   }
   if (!result)
   {
      return 1;
   }
   snprintf(where, MISC_LENGTH, "%s", result);
   free(result);
   return 0;
}

static int
to_create_slot(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case CREATE_SLOT_YES:
         snprintf(where, MISC_LENGTH, "%s", "yes");
         break;
      case CREATE_SLOT_NO:
         snprintf(where, MISC_LENGTH, "%s", "no");
         break;
      case CREATE_SLOT_UNDEFINED:
         snprintf(where, MISC_LENGTH, "%s", "undefined");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_clustering(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case CLUSTERING_YES:
         snprintf(where, MISC_LENGTH, "%s", "yes");
         break;
      case CLUSTERING_NO:
         snprintf(where, MISC_LENGTH, "%s", "no");
         break;
      case CLUSTERING_UNKNOWN:
         snprintf(where, MISC_LENGTH, "%s", "unknown");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_hugepage(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case HUGEPAGE_OFF:
         snprintf(where, MISC_LENGTH, "%s", "off");
         break;
      case HUGEPAGE_TRY:
         snprintf(where, MISC_LENGTH, "%s", "try");
         break;
      case HUGEPAGE_ON:
         snprintf(where, MISC_LENGTH, "%s", "on");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_direct_io(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case DIRECT_IO_OFF:
         snprintf(where, MISC_LENGTH, "%s", "off");
         break;
      case DIRECT_IO_AUTO:
         snprintf(where, MISC_LENGTH, "%s", "auto");
         break;
      case DIRECT_IO_ON:
         snprintf(where, MISC_LENGTH, "%s", "on");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_log_type(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case PGMONETA_LOGGING_TYPE_FILE:
         snprintf(where, MISC_LENGTH, "%s", "file");
         break;
      case PGMONETA_LOGGING_TYPE_CONSOLE:
         snprintf(where, MISC_LENGTH, "%s", "console");
         break;
      case PGMONETA_LOGGING_TYPE_SYSLOG:
         snprintf(where, MISC_LENGTH, "%s", "syslog");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_log_level(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case PGMONETA_LOGGING_LEVEL_DEBUG1:
      case PGMONETA_LOGGING_LEVEL_DEBUG2:
         snprintf(where, MISC_LENGTH, "%s", "debug");
         break;
      case PGMONETA_LOGGING_LEVEL_INFO:
         snprintf(where, MISC_LENGTH, "%s", "info");
         break;
      case PGMONETA_LOGGING_LEVEL_WARN:
         snprintf(where, MISC_LENGTH, "%s", "warn");
         break;
      case PGMONETA_LOGGING_LEVEL_ERROR:
         snprintf(where, MISC_LENGTH, "%s", "error");
         break;
      case PGMONETA_LOGGING_LEVEL_FATAL:
         snprintf(where, MISC_LENGTH, "%s", "fatal");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_log_mode(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case PGMONETA_LOGGING_MODE_CREATE:
         snprintf(where, MISC_LENGTH, "%s", "create");
         break;
      case PGMONETA_LOGGING_MODE_APPEND:
         snprintf(where, MISC_LENGTH, "%s", "append");
         break;
      default:
         return 1;
   }
   return 0;
}

static int
to_update_process_title(char* where, int value)
{
   if (!where)
   {
      return 1;
   }
   switch (value)
   {
      case UPDATE_PROCESS_TITLE_NEVER:
         snprintf(where, MISC_LENGTH, "%s", "never");
         break;
      case UPDATE_PROCESS_TITLE_STRICT:
         snprintf(where, MISC_LENGTH, "%s", "strict");
         break;
      case UPDATE_PROCESS_TITLE_MINIMAL:
         snprintf(where, MISC_LENGTH, "%s", "minimal");
         break;
      case UPDATE_PROCESS_TITLE_VERBOSE:
         snprintf(where, MISC_LENGTH, "%s", "verbose");
         break;
      default:
         return 1;
   }
   return 0;
}

static void
add_configuration_response(struct json* res)
{
   struct main_configuration* config = NULL;

   config = (struct main_configuration*)shmem;

   char* ret = get_retention_string(config->retention_days, config->retention_weeks, config->retention_months, config->retention_years);
   // JSON of main configuration
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_HOST, (uintptr_t)config->host, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_UNIX_SOCKET_DIR, (uintptr_t)config->common.unix_socket_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_BASE_DIR, (uintptr_t)config->base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_METRICS, (uintptr_t)config->metrics, ValueInt64);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_CONSOLE, (uintptr_t)config->console, ValueInt64);
   pgmoneta_json_put_time_value(res, CONFIGURATION_ARGUMENT_METRICS_CACHE_MAX_AGE, config->metrics_cache_max_age, FORMAT_TIME_S);
   pgmoneta_json_put_size_value(res, CONFIGURATION_ARGUMENT_METRICS_CACHE_MAX_SIZE, config->metrics_cache_max_size);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_MANAGEMENT, (uintptr_t)config->management, ValueInt64);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_COMPRESSION, config->compression_type, to_compression);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_COMPRESSION_LEVEL, (uintptr_t)config->compression_level, ValueInt64);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_WORKERS, (uintptr_t)config->workers, ValueInt64);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_PROGRESS, (uintptr_t)config->progress, ValueBool);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_STORAGE_ENGINE, config->storage_engine, to_storage_engine);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_ENCRYPTION, config->common.encryption, to_encryption);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_CREATE_SLOT, config->create_slot, to_create_slot);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_HOSTNAME, (uintptr_t)config->ssh_hostname, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_USERNAME, (uintptr_t)config->ssh_username, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_BASE_DIR, (uintptr_t)config->ssh_base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_CIPHERS, (uintptr_t)config->ssh_ciphers, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_PUBLIC_KEY_FILE, (uintptr_t)config->ssh_public_key_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SSH_PRIVATE_KEY_FILE, (uintptr_t)config->ssh_private_key_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_USE_TLS, (uintptr_t)config->s3.use_tls, ValueInt32);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_STORAGE_CLASS, (uintptr_t)config->s3.storage_class, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_ENDPOINT, (uintptr_t)config->s3.endpoint, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_PORT, (uintptr_t)config->s3.port, ValueInt32);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_REGION, (uintptr_t)config->s3.region, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_ACCESS_KEY_ID, (uintptr_t)config->s3.access_key_id, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_SECRET_ACCESS_KEY, (uintptr_t)config->s3.secret_access_key, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_BUCKET, (uintptr_t)config->s3.bucket, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_BASE_DIR, (uintptr_t)config->s3.base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_AZURE_BASE_DIR, (uintptr_t)config->azure_base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_AZURE_STORAGE_ACCOUNT, (uintptr_t)config->azure_storage_account, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_AZURE_CONTAINER, (uintptr_t)config->azure_container, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_AZURE_SHARED_KEY, (uintptr_t)config->azure_shared_key, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_USE_TLS, (uintptr_t)config->gcs.use_tls, ValueInt32);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_ENDPOINT, (uintptr_t)config->gcs.endpoint, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_PORT, (uintptr_t)config->gcs.port, ValueInt32);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_BUCKET, (uintptr_t)config->gcs.bucket, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_BASE_DIR, (uintptr_t)config->gcs.base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_CREDENTIALS_FILE, (uintptr_t)config->gcs.credentials_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_WORKSPACE, (uintptr_t)config->workspace, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_RETENTION, (uintptr_t)ret, ValueString);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_LOG_TYPE, config->common.log_type, to_log_type);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_LOG_LEVEL, config->common.log_level, to_log_level);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_LOG_PATH, (uintptr_t)config->common.log_path, ValueString);
   pgmoneta_json_put_time_value(res, CONFIGURATION_ARGUMENT_LOG_ROTATION_AGE, config->common.log_rotation_age, FORMAT_TIME_S);
   pgmoneta_json_put_size_value(res, CONFIGURATION_ARGUMENT_LOG_ROTATION_SIZE, config->common.log_rotation_size);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_LOG_LINE_PREFIX, (uintptr_t)config->common.log_line_prefix, ValueString);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_LOG_MODE, config->common.log_mode, to_log_mode);
   pgmoneta_json_put_time_value(res, CONFIGURATION_ARGUMENT_AUTHENTICATION_TIMEOUT, config->authentication_timeout, FORMAT_TIME_S);
   pgmoneta_json_put_time_value(res, CONFIGURATION_ARGUMENT_BLOCKING_TIMEOUT, config->blocking_timeout, FORMAT_TIME_S);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_TLS, (uintptr_t)config->tls, ValueBool);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_TLS_CERT_FILE, (uintptr_t)config->tls_cert_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_TLS_CA_FILE, (uintptr_t)config->tls_ca_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_TLS_KEY_FILE, (uintptr_t)config->tls_key_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_METRICS_CERT_FILE, (uintptr_t)config->metrics_cert_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_METRICS_KEY_FILE, (uintptr_t)config->metrics_key_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_METRICS_CA_FILE, (uintptr_t)config->metrics_ca_file, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_LIBEV, (uintptr_t)config->libev, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_MAX_RATE, (uintptr_t)config->max_rate, ValueInt64);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_CLUSTERING, (uintptr_t)config->clustering, ValueInt64);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_CLUSTERING_ID, (uintptr_t)config->clustering_id, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_CLUSTERING_NODES, (uintptr_t)config->clustering_nodes, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_CLUSTERING_BASE_DIR, (uintptr_t)config->clustering_base_dir, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_MANIFEST, (uintptr_t)"SHA512", ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_KEEP_ALIVE, (uintptr_t)config->common.keep_alive, ValueBool);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_NODELAY, (uintptr_t)config->common.nodelay, ValueBool);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_NON_BLOCKING, (uintptr_t)config->common.non_blocking, ValueBool);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_BACKLOG, (uintptr_t)config->backlog, ValueInt64);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_HUGEPAGE, config->hugepage, to_hugepage);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_DIRECT_IO, config->common.direct_io, to_direct_io);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_PIDFILE, (uintptr_t)config->pidfile, ValueString);
   pgmoneta_json_put_enum_value(res, CONFIGURATION_ARGUMENT_UPDATE_PROCESS_TITLE, config->update_process_title, to_update_process_title);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_MAIN_CONF_PATH, (uintptr_t)config->common.configuration_path, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_USER_CONF_PATH, (uintptr_t)config->common.users_path, ValueString);
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_ADMIN_CONF_PATH, (uintptr_t)config->common.admins_path, ValueString);
   pgmoneta_json_put_time_value(res, CONFIGURATION_ARGUMENT_VERIFICATION, config->verification, FORMAT_TIME_S);

   free(ret);
}

static void
add_servers_configuration_response(struct json* res)
{
   struct main_configuration* config = NULL;
   struct json* servers_section = NULL;
   struct json* server_conf = NULL;
   char* ret = NULL;
   char* hot_standby = NULL;
   int i = 0;
   int j = 0;

   config = (struct main_configuration*)shmem;

   if (pgmoneta_json_create(&servers_section))
   {
      pgmoneta_log_error("Failed to create servers section JSON");
      goto error;
   }

   for (i = 0; i < config->common.number_of_servers; i++)
   {
      ret = NULL;
      hot_standby = NULL;

      if (pgmoneta_json_create(&server_conf))
      {
         pgmoneta_log_error("Failed to create server configuration JSON for %s",
                            config->common.servers[i].name);
         goto error;
      }

      ret = get_retention_string(config->common.servers[i].retention_days,
                                 config->common.servers[i].retention_weeks,
                                 config->common.servers[i].retention_months,
                                 config->common.servers[i].retention_years);

      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_HOST, (uintptr_t)config->common.servers[i].host, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_PORT, (uintptr_t)config->common.servers[i].port, ValueInt64);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_USER, (uintptr_t)config->common.servers[i].username, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_ONLINE, (uintptr_t)config->common.servers[i].online, ValueBool);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_WAL_SLOT, (uintptr_t)config->common.servers[i].wal_slot, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_CREATE_SLOT, (uintptr_t)config->common.servers[i].create_slot, ValueInt32);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_FOLLOW, (uintptr_t)config->common.servers[i].follow, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_WORKSPACE, (uintptr_t)config->common.servers[i].workspace, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_RETENTION, (uintptr_t)ret, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_WAL_SHIPPING, (uintptr_t)config->common.servers[i].wal_shipping, ValueString);

      // Compose hot_standby as comma-separated string
      for (j = 0; j < config->common.servers[i].number_of_hot_standbys; j++)
      {
         if (j > 0)
         {
            hot_standby = pgmoneta_append(hot_standby, ",");
         }
         hot_standby = pgmoneta_append(hot_standby, config->common.servers[i].hot_standby[j]);
      }
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_HOT_STANDBY, (uintptr_t)hot_standby, ValueString);
      free(hot_standby);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_USE_TLS, (uintptr_t)config->common.servers[i].s3.use_tls, ValueInt32);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_STORAGE_CLASS, (uintptr_t)config->common.servers[i].s3.storage_class, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_ENDPOINT, (uintptr_t)config->common.servers[i].s3.endpoint, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_PORT, (uintptr_t)config->common.servers[i].s3.port, ValueInt32);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_REGION, (uintptr_t)config->common.servers[i].s3.region, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_ACCESS_KEY_ID, (uintptr_t)config->common.servers[i].s3.access_key_id, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_SECRET_ACCESS_KEY, (uintptr_t)config->common.servers[i].s3.secret_access_key, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_BUCKET, (uintptr_t)config->common.servers[i].s3.bucket, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_S3_BASE_DIR, (uintptr_t)config->common.servers[i].s3.base_dir, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_USE_TLS, (uintptr_t)config->common.servers[i].gcs.use_tls, ValueInt32);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_ENDPOINT, (uintptr_t)config->common.servers[i].gcs.endpoint, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_PORT, (uintptr_t)config->common.servers[i].gcs.port, ValueInt32);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_BUCKET, (uintptr_t)config->common.servers[i].gcs.bucket, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_BASE_DIR, (uintptr_t)config->common.servers[i].gcs.base_dir, ValueString);
      pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_GCS_CREDENTIALS_FILE, (uintptr_t)config->common.servers[i].gcs.credentials_file, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_HOT_STANDBY_OVERRIDES, (uintptr_t)config->common.servers[i].hot_standby_overrides, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_HOT_STANDBY_TABLESPACES, (uintptr_t)config->common.servers[i].hot_standby_tablespaces, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_WORKERS, (uintptr_t)config->common.servers[i].workers, ValueInt64);
      pgmoneta_json_put_enum_value(server_conf, CONFIGURATION_ARGUMENT_CLUSTERING, config->common.servers[i].clustering, to_clustering);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_MAX_RATE, (uintptr_t)config->common.servers[i].max_rate, ValueInt64);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_PROGRESS, pgmoneta_is_progress_enabled(i), ValueBool);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_MANIFEST, (uintptr_t)"SHA512", ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_TLS_CERT_FILE, (uintptr_t)config->common.servers[i].tls_cert_file, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_TLS_CA_FILE, (uintptr_t)config->common.servers[i].tls_ca_file, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_TLS_KEY_FILE, (uintptr_t)config->common.servers[i].tls_key_file, ValueString);
      pgmoneta_json_put(server_conf, CONFIGURATION_ARGUMENT_EXTRA, (uintptr_t)config->common.servers[i].extra, ValueString);

      // Add this server to the servers section using server name as key
      pgmoneta_json_put(servers_section, config->common.servers[i].name, (uintptr_t)server_conf, ValueJSON);

      free(ret);
      server_conf = NULL;
   }

   // Add the servers section to the main response
   pgmoneta_json_put(res, CONFIGURATION_ARGUMENT_SERVER, (uintptr_t)servers_section, ValueJSON);
   return;

error:
   if (server_conf != NULL)
   {
      pgmoneta_json_destroy(server_conf);
      server_conf = NULL;
   }
   if (servers_section != NULL)
   {
      pgmoneta_json_destroy(servers_section);
      servers_section = NULL;
   }
   if (ret != NULL)
   {
      free(ret);
      ret = NULL;
   }
   if (hot_standby != NULL)
   {
      free(hot_standby);
      hot_standby = NULL;
   }
   return;
}

void
pgmoneta_conf_get(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload)
{
   char* en = NULL;
   int ec = -1;
   struct json* response = NULL;
   char* elapsed = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;

   pgmoneta_start_logging();
   pgmoneta_memory_init();

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_CONF_GET_ERROR;
      pgmoneta_log_error("Conf Get: Error creating json object (%d)", MANAGEMENT_ERROR_CONF_GET_ERROR);
      goto error;
   }

   add_configuration_response(response);
   add_servers_configuration_response(response);

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_response_ok(ssl, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_CONF_GET_NETWORK;
      pgmoneta_log_error("Conf Get: Error sending response");

      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);

   pgmoneta_log_info("Conf Get (Elapsed: %s)", elapsed);

   free(elapsed);

   pgmoneta_json_destroy(payload);

   pgmoneta_disconnect(client_fd);

   pgmoneta_memory_destroy();
   pgmoneta_stop_logging();

   exit(0);

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL, ec != -1 ? ec : MANAGEMENT_ERROR_CONF_GET_ERROR,
                                      en != NULL ? en : NAME, compression, encryption, payload);

   pgmoneta_json_destroy(payload);

   pgmoneta_disconnect(client_fd);

   pgmoneta_memory_destroy();
   pgmoneta_stop_logging();

   exit(1);
}

int
pgmoneta_conf_set(SSL* ssl, int client_fd, uint8_t compression, uint8_t encryption, struct json* payload, bool* restart_required)
{
   char* en = NULL;
   int ec = -1;
   struct json* response = NULL;
   struct json* request = NULL;
   char* config_key = NULL;
   char* config_value = NULL;
   char* elapsed = NULL;
   struct timespec start_t;
   struct timespec end_t;
   double total_seconds;
   char old_value[MISC_LENGTH];
   char new_value[MISC_LENGTH];
   struct config_key_info key_info;

   pgmoneta_start_logging();
   pgmoneta_memory_init();

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &start_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &start_t);
#endif

   *restart_required = false;

   // Extract config_key and config_value from request
   request = (struct json*)pgmoneta_json_get(payload, MANAGEMENT_CATEGORY_REQUEST);
   if (!request)
   {
      ec = MANAGEMENT_ERROR_CONF_SET_NOREQUEST;
      pgmoneta_log_error("Conf Set: No request category found in payload (%d)", MANAGEMENT_ERROR_CONF_SET_NOREQUEST);
      goto error;
   }

   config_key = (char*)pgmoneta_json_get(request, MANAGEMENT_ARGUMENT_CONFIG_KEY);
   config_value = (char*)pgmoneta_json_get(request, MANAGEMENT_ARGUMENT_CONFIG_VALUE);

   if (!config_key || !config_value)
   {
      ec = MANAGEMENT_ERROR_CONF_SET_NOCONFIG_KEY_OR_VALUE;
      pgmoneta_log_error("Conf Set: No config key or config value in request (%d)", MANAGEMENT_ERROR_CONF_SET_NOCONFIG_KEY_OR_VALUE);
      goto error;
   }

   if (!is_valid_config_key(config_key, &key_info))
   {
      ec = MANAGEMENT_ERROR_CONF_SET_ERROR;
      pgmoneta_log_error("Conf Set: Invalid config key format: %s", config_key);
      goto error;
   }

   // Get old value before applying changes
   memset(old_value, 0, MISC_LENGTH);
   if (write_config_value(old_value, config_key, MISC_LENGTH))
   {
      pgmoneta_snprintf(old_value, MISC_LENGTH, "<unknown>");
   }

   // Apply configuration change
   if (apply_configuration(config_key, config_value, &key_info, restart_required))
   {
      ec = MANAGEMENT_ERROR_CONF_SET_ERROR;
      pgmoneta_log_error("Conf Set: Failed to apply configuration change %s=%s", config_key, config_value);
      goto error;
   }

   // Create response
   if (pgmoneta_management_create_response(payload, -1, &response))
   {
      ec = MANAGEMENT_ERROR_CONF_SET_ERROR;
      pgmoneta_log_error("Conf Set: Error creating json object (%d)", MANAGEMENT_ERROR_CONF_SET_ERROR);
      goto error;
   }

   // Get new value after applying changes
   memset(new_value, 0, MISC_LENGTH);
   if (write_config_value(new_value, config_key, MISC_LENGTH))
   {
      pgmoneta_snprintf(new_value, MISC_LENGTH, "<unknown>");
   }

   if (*restart_required)
   {
      // Restart required - configuration not applied
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_STATUS, (uintptr_t)CONFIGURATION_STATUS_RESTART_REQUIRED, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_MESSAGE, (uintptr_t)CONFIGURATION_MESSAGE_RESTART_REQUIRED, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_CONFIG_KEY, (uintptr_t)config_key, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_REQUESTED_VALUE, (uintptr_t)config_value, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_CURRENT_VALUE, (uintptr_t)old_value, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_RESTART_REQUIRED, (uintptr_t)true, ValueBool);

      pgmoneta_log_info("Conf Set: Restart required for %s=%s. Current value: %s", config_key, config_value, old_value);
   }
   else
   {
      //Success - configuration applied
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_STATUS, (uintptr_t)CONFIGURATION_STATUS_SUCCESS, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_MESSAGE, (uintptr_t)CONFIGURATION_MESSAGE_SUCCESS, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_CONFIG_KEY, (uintptr_t)config_key, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_OLD_VALUE, (uintptr_t)old_value, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_NEW_VALUE, (uintptr_t)new_value, ValueString);
      pgmoneta_json_put(response, CONFIGURATION_RESPONSE_RESTART_REQUIRED, (uintptr_t)false, ValueBool);
      pgmoneta_log_info("Conf Set: Successfully applied %s: %s -> %s", config_key, old_value, new_value);
   }

#ifdef HAVE_FREEBSD
   clock_gettime(CLOCK_MONOTONIC_FAST, &end_t);
#else
   clock_gettime(CLOCK_MONOTONIC_RAW, &end_t);
#endif

   if (pgmoneta_management_response_ok(ssl, client_fd, start_t, end_t, compression, encryption, payload))
   {
      ec = MANAGEMENT_ERROR_CONF_SET_NETWORK;
      pgmoneta_log_error("Conf Set: Error sending response");
      goto error;
   }

   elapsed = pgmoneta_get_timestamp_string(start_t, end_t, &total_seconds);
   pgmoneta_log_info("Conf Set (Elapsed: %s)", elapsed);

   if (elapsed)
   {
      free(elapsed);
      elapsed = NULL;
   }

   pgmoneta_json_destroy(payload);
   pgmoneta_disconnect(client_fd);
   pgmoneta_log_info("Configuration set operation completed successfully");
   pgmoneta_memory_destroy();
   pgmoneta_stop_logging();
   return 0;

error:

   pgmoneta_management_response_error(ssl, client_fd, NULL, ec != -1 ? ec : MANAGEMENT_ERROR_CONF_SET_ERROR,
                                      en != NULL ? en : NAME, compression, encryption, payload);

   if (elapsed)
   {
      free(elapsed);
   }

   pgmoneta_json_destroy(payload);
   pgmoneta_disconnect(client_fd);
   pgmoneta_memory_destroy();
   pgmoneta_stop_logging();

   // ADD PROPER ERROR LOGGING HERE
   pgmoneta_log_error("Configuration set operation failed with error code: %d", ec != -1 ? ec : MANAGEMENT_ERROR_CONF_SET_ERROR);
   pgmoneta_log_error("Configuration change failed, not applying changes");

   return 1;
}

static bool
is_valid_config_key(const char* config_key, struct config_key_info* key_info)
{
   struct main_configuration* config;
   int dot_count = 0;
   int begin = 0, end = -1;

   if (!config_key || strlen(config_key) == 0 || !key_info)
   {
      return false;
   }

   config = (struct main_configuration*)shmem;

   // Initialize output structure
   memset(key_info, 0, sizeof(struct config_key_info));

   // Basic format validation
   size_t len = strlen(config_key);
   if (config_key[0] == '.' || config_key[len - 1] == '.')
   {
      pgmoneta_log_debug("Invalid config key: starts or ends with dot: %s", config_key);
      return false;
   }

   // Check for consecutive dots and count total dots
   for (size_t i = 0; i < len - 1; i++)
   {
      if (config_key[i] == '.')
      {
         dot_count++;
         if (config_key[i + 1] == '.')
         {
            pgmoneta_log_debug("Invalid config key: consecutive dots: %s", config_key);
            return false;
         }
      }
   }
   if (config_key[len - 1] == '.')
   {
      dot_count++;
   }

   if (dot_count > 2)
   {
      pgmoneta_log_debug("Invalid config key: too many dots (%d): %s", dot_count, config_key);
      return false;
   }

   // Parse the key into components
   for (size_t i = 0; i < len; i++)
   {
      if (config_key[i] == '.')
      {
         if (!strlen(key_info->section))
         {
            // First dot: extract section
            memcpy(key_info->section, &config_key[begin], i - begin);
            key_info->section[i - begin] = '\0';
            begin = i + 1;
         }
         else if (!strlen(key_info->context))
         {
            // Second dot: extract context
            memcpy(key_info->context, &config_key[begin], i - begin);
            key_info->context[i - begin] = '\0';
            begin = i + 1;
         }
      }
      end = i;
   }

   // Extract the final part (key) and determine configuration type
   if (dot_count == 0)
   {
      // Case: "workers" (direct key access - treated as main config)
      memcpy(key_info->key, config_key, strlen(config_key));
      key_info->key[strlen(config_key)] = '\0';
      strcpy(key_info->section, PGMONETA_MAIN_INI_SECTION);
      key_info->is_main_section = true;
      key_info->section_type = 0;
   }
   else if (dot_count == 1)
   {
      // Case: "pgmoneta.workers" (main section)
      memcpy(key_info->key, &config_key[begin], end - begin + 1);
      key_info->key[end - begin + 1] = '\0';

      if (!strncmp(key_info->section, PGMONETA_MAIN_INI_SECTION, MISC_LENGTH))
      {
         key_info->is_main_section = true;
         key_info->section_type = 0;
      }
      else
      {
         pgmoneta_log_debug("Invalid section for single dot notation: %s (expected 'pgmoneta')", key_info->section);
         return false;
      }
   }
   else if (dot_count == 2)
   {
      // Case: "server.primary.host" (server section)
      memcpy(key_info->key, &config_key[begin], end - begin + 1);
      key_info->key[end - begin + 1] = '\0';
      key_info->is_main_section = false;

      if (!strncmp(key_info->section, "server", MISC_LENGTH))
      {
         key_info->section_type = 1;
      }
      else
      {
         pgmoneta_log_debug("Unknown section type: %s (expected 'server')", key_info->section);
         return false;
      }
   }

   // Validate that entries exist in current configuration
   switch (key_info->section_type)
   {
      case 0: // Main section
         // All main keys are valid if they exist in the parsing logic
         break;

      case 1: // Server section
      {
         bool server_found = false;
         for (int i = 0; i < config->common.number_of_servers; i++)
         {
            if (!strncmp(config->common.servers[i].name, key_info->context, MISC_LENGTH))
            {
               server_found = true;
               break;
            }
         }
         if (!server_found)
         {
            pgmoneta_log_debug("Server '%s' not found in configuration", key_info->context);
            return false;
         }
      }
      break;

      default:
         pgmoneta_log_debug("Unknown section type: %d", key_info->section_type);
         return false;
   }

   return true;
}

static int
apply_configuration(char* config_key, char* config_value,
                    struct config_key_info* key_info,
                    bool* restart_required)
{
   struct main_configuration* current_config;
   struct main_configuration* temp_config;
   size_t config_size = 0;

   // Initialize restart flag
   *restart_required = false;

   // Get the currently running configuration
   current_config = (struct main_configuration*)shmem;

   // Create temporary configuration
   config_size = sizeof(struct main_configuration);
   if (pgmoneta_create_shared_memory(config_size, HUGEPAGE_OFF, (void**)&temp_config))
   {
      goto error;
   }

   // Copy current config to temp
   memcpy(temp_config, current_config, config_size);

   // Apply configuration changes using the provided key_info
   pgmoneta_log_debug("Applying configuration: section='%s', context='%s', key='%s', section_type=%d",
                      key_info->section, key_info->context, key_info->key, key_info->section_type);

   switch (key_info->section_type)
   {
      case 0: // Main configuration
         if (apply_main_configuration(temp_config, NULL, PGMONETA_MAIN_INI_SECTION, key_info->key, config_value))
         {
            goto error;
         }
         break;

      case 1: // Server configuration
      {
         for (int i = 0; i < temp_config->common.number_of_servers; i++)
         {
            if (!strncmp(temp_config->common.servers[i].name, key_info->context, MISC_LENGTH))
            {
               if (apply_main_configuration(temp_config, &temp_config->common.servers[i], key_info->context, key_info->key, config_value))
               {
                  goto error;
               }
               break;
            }
         }
      }
      break;

      default:
         pgmoneta_log_error("Unknown section type: %d", key_info->section_type);
         goto error;
   }

   // Validate the temporary configuration
   if (pgmoneta_validate_main_configuration(temp_config))
   {
      pgmoneta_log_error("Configuration validation failed for %s = %s", config_key, config_value);
      goto error;
   }

   // Check if restart is required by comparing configurations
   *restart_required = transfer_configuration(current_config, temp_config);

   if (*restart_required)
   {
      pgmoneta_log_info("Configuration change %s = %s requires restart - changes not applied", config_key, config_value);
      // Don't apply changes if restart is required
   }
   else
   {
      // Apply the changes for real
      transfer_configuration(current_config, temp_config);
      pgmoneta_log_info("Configuration change %s = %s applied successfully", config_key, config_value);
   }

   // Clean up
   if (pgmoneta_destroy_shared_memory((void*)temp_config, config_size))
   {
      goto error;
   }

   return 0;

error:
   if (temp_config != NULL)
   {
      pgmoneta_destroy_shared_memory((void*)temp_config, config_size);
   }
   return 1;
}

static int
apply_main_configuration(struct main_configuration* config, struct server* srv, char* section __attribute__((unused)), char* key, char* value)
{
   size_t max;
   bool unknown = false;

   // Server-specific configuration
   if (srv != NULL)
   {
      if (pgmoneta_compare_string(key, "host"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(srv->host, value, max);
         srv->host[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "port"))
      {
         if (as_int(value, &srv->port))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "user"))
      {
         max = strlen(value);
         if (max > MAX_USERNAME_LENGTH - 1)
         {
            max = MAX_USERNAME_LENGTH - 1;
         }
         memcpy(srv->username, value, max);
         srv->username[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "wal_slot"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(srv->wal_slot, value, max);
         srv->wal_slot[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "create_slot"))
      {
         if (as_create_slot(value, &srv->create_slot))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "follow"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(srv->follow, value, max);
         srv->follow[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "workers"))
      {
         if (as_int(value, &srv->workers))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "clustering"))
      {
         if (as_clustering(value, &srv->clustering))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "max_rate"))
      {
         if (as_int(value, &srv->max_rate))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "retention"))
      {
         srv->retention_days = -1;
         srv->retention_weeks = -1;
         srv->retention_months = -1;
         srv->retention_years = -1;
         if (as_retention(value, &srv->retention_days, &srv->retention_weeks, &srv->retention_months, &srv->retention_years))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "progress"))
      {
         if (pgmoneta_compare_string(value, "on") || pgmoneta_compare_string(value, "true") || pgmoneta_compare_string(value, "1"))
         {
            srv->progress_enabled = 1;
         }
         else if (pgmoneta_compare_string(value, "off") || pgmoneta_compare_string(value, "false") || pgmoneta_compare_string(value, "0"))
         {
            srv->progress_enabled = 0;
         }
      }
      else
      {
         unknown = true;
      }
   }
   else
   {
      // Main configuration
      if (pgmoneta_compare_string(key, "host"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(config->host, value, max);
         config->host[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "metrics"))
      {
         if (as_int(value, &config->metrics))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "nagios"))
      {
         if (as_int(value, &config->nagios))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "console"))
      {
         if (as_int(value, &config->console))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "management"))
      {
         if (as_int(value, &config->management))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "workers"))
      {
         if (as_int(value, &config->workers))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "log_level"))
      {
         config->common.log_level = as_logging_level(value);
      }
      else if (pgmoneta_compare_string(key, "log_type"))
      {
         config->common.log_type = as_logging_type(value);
      }
      else if (pgmoneta_compare_string(key, "log_path"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(config->common.log_path, value, max);
         config->common.log_path[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "compression"))
      {
         if (as_compression(value, &config->compression_type))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "compression_level"))
      {
         if (as_int(value, &config->compression_level))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "retention"))
      {
         config->retention_days = -1;
         config->retention_weeks = -1;
         config->retention_months = -1;
         config->retention_years = -1;
         if (as_retention(value, &config->retention_days, &config->retention_weeks, &config->retention_months, &config->retention_years))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "max_rate"))
      {
         if (as_int(value, &config->max_rate))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "verification"))
      {
         if (as_seconds(value, &config->verification, PGMONETA_TIME_DISABLED))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "authentication_timeout"))
      {
         if (as_seconds(value, &config->authentication_timeout, PGMONETA_TIME_SEC(5)))
         {
            unknown = true;
         }

         if (pgmoneta_time_convert(config->authentication_timeout, FORMAT_TIME_S) < 1)
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "blocking_timeout"))
      {
         if (as_seconds(value, &config->blocking_timeout, PGMONETA_TIME_SEC(DEFAULT_BLOCKING_TIMEOUT)))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "metrics_cache_max_age"))
      {
         if (as_seconds(value, &config->metrics_cache_max_age, PGMONETA_TIME_DISABLED))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "log_rotation_age"))
      {
         if (as_seconds(value, &config->common.log_rotation_age, PGMONETA_TIME_DISABLED))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "progress"))
      {
         if (pgmoneta_compare_string(value, "on") || pgmoneta_compare_string(value, "true") || pgmoneta_compare_string(value, "1"))
         {
            config->progress = true;
         }
         else if (pgmoneta_compare_string(value, "off") || pgmoneta_compare_string(value, "false") || pgmoneta_compare_string(value, "0"))
         {
            config->progress = false;
         }
      }
      else if (pgmoneta_compare_string(key, "clustering"))
      {
         if (as_int(value, &config->clustering))
         {
            unknown = true;
         }
      }
      else if (pgmoneta_compare_string(key, "clustering_id"))
      {
         max = strlen(value);
         if (max > MISC_LENGTH - 1)
         {
            max = MISC_LENGTH - 1;
         }
         memcpy(config->clustering_id, value, max);
         config->clustering_id[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "clustering_nodes"))
      {
         max = strlen(value);
         if (max > MAX_VALUE - 1)
         {
            max = MAX_VALUE - 1;
         }
         memcpy(config->clustering_nodes, value, max);
         config->clustering_nodes[max] = '\0';
      }
      else if (pgmoneta_compare_string(key, "clustering_base_dir"))
      {
         max = strlen(value);
         if (max > MAX_PATH - 1)
         {
            max = MAX_PATH - 1;
         }
         memcpy(config->clustering_base_dir, value, max);
         config->clustering_base_dir[max] = '\0';
      }
      else
      {
         unknown = true;
      }
   }

   if (unknown)
   {
      pgmoneta_log_error("Unknown configuration key: %s", key);
      return 1;
   }

   return 0;
}

static int
write_config_value(char* buffer, char* config_key, size_t buffer_size)
{
   struct main_configuration* config;
   struct config_key_info key_info;

   if (!buffer || !config_key || buffer_size == 0)
   {
      return 1;
   }

   config = (struct main_configuration*)shmem;

   if (!is_valid_config_key(config_key, &key_info))
   {
      return 1;
   }

   memset(buffer, 0, buffer_size);

   switch (key_info.section_type)
   {
      case 0: // Main configuration
         if (pgmoneta_compare_string(key_info.key, "host"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->host);
         }
         else if (pgmoneta_compare_string(key_info.key, "metrics"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->metrics);
         }
         else if (pgmoneta_compare_string(key_info.key, "console"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->console);
         }
         else if (pgmoneta_compare_string(key_info.key, "management"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->management);
         }
         else if (pgmoneta_compare_string(key_info.key, "workers"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->workers);
         }
         else if (pgmoneta_compare_string(key_info.key, "log_level"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->common.log_level);
         }
         else if (pgmoneta_compare_string(key_info.key, "log_type"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->common.log_type);
         }
         else if (pgmoneta_compare_string(key_info.key, "log_path"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->common.log_path);
         }
         else if (pgmoneta_compare_string(key_info.key, "compression"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->compression_type);
         }
         else if (pgmoneta_compare_string(key_info.key, "compression_level"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->compression_level);
         }
         else if (pgmoneta_compare_string(key_info.key, "storage_engine"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->storage_engine);
         }
         else if (pgmoneta_compare_string(key_info.key, "max_rate"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->max_rate);
         }
         else if (pgmoneta_compare_string(key_info.key, "verification"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%" PRId64, pgmoneta_time_convert(config->verification, FORMAT_TIME_S));
         }
         else if (pgmoneta_compare_string(key_info.key, "retention"))
         {
            char* ret = get_retention_string(config->retention_days, config->retention_weeks, config->retention_months, config->retention_years);
            pgmoneta_snprintf(buffer, buffer_size, "%s", ret ? ret : "");
            free(ret);
         }
         else if (pgmoneta_compare_string(key_info.key, "progress"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->progress ? "on" : "off");
         }
         else if (pgmoneta_compare_string(key_info.key, "clustering"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%d", config->clustering);
         }
         else if (pgmoneta_compare_string(key_info.key, "clustering_id"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->clustering_id);
         }
         else if (pgmoneta_compare_string(key_info.key, "clustering_nodes"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->clustering_nodes);
         }
         else if (pgmoneta_compare_string(key_info.key, "clustering_base_dir"))
         {
            pgmoneta_snprintf(buffer, buffer_size, "%s", config->clustering_base_dir);
         }
         else
         {
            pgmoneta_log_debug("Unknown main configuration key: %s", key_info.key);
            return 1; // Unknown key
         }
         break;

      case 1: // Server configuration
      {
         bool server_found = false;
         for (int i = 0; i < config->common.number_of_servers; i++)
         {
            if (!strncmp(config->common.servers[i].name, key_info.context, MISC_LENGTH))
            {
               struct server* srv = &config->common.servers[i];
               server_found = true;

               if (pgmoneta_compare_string(key_info.key, "host"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->host);
               }
               else if (pgmoneta_compare_string(key_info.key, "port"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->port);
               }
               else if (pgmoneta_compare_string(key_info.key, "user"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->username);
               }
               else if (pgmoneta_compare_string(key_info.key, "wal_slot"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->wal_slot);
               }
               else if (pgmoneta_compare_string(key_info.key, "create_slot"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->create_slot);
               }
               else if (pgmoneta_compare_string(key_info.key, "follow"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->follow);
               }
               else if (pgmoneta_compare_string(key_info.key, "workers"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->workers);
               }
               else if (pgmoneta_compare_string(key_info.key, "clustering"))
               {
                  to_clustering(buffer, srv->clustering);
               }
               else if (pgmoneta_compare_string(key_info.key, "max_rate"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->max_rate);
               }
               else if (pgmoneta_compare_string(key_info.key, "retention"))
               {
                  char* ret = get_retention_string(srv->retention_days, srv->retention_weeks, srv->retention_months, srv->retention_years);
                  pgmoneta_snprintf(buffer, buffer_size, "%s", ret ? ret : "");
                  free(ret);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_use_tls"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.use_tls ? "true" : "false");
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_storage_class"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.storage_class);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_endpoint"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.endpoint);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_port"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->s3.port);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_region"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.region);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_access_key_id"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.access_key_id);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_secret_access_key"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.secret_access_key);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_bucket"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.bucket);
               }
               else if (pgmoneta_compare_string(key_info.key, "s3_base_dir"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->s3.base_dir);
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_use_tls"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->gcs.use_tls ? "true" : "false");
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_endpoint"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->gcs.endpoint);
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_port"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%d", srv->gcs.port);
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_bucket"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->gcs.bucket);
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_base_dir"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->gcs.base_dir);
               }
               else if (pgmoneta_compare_string(key_info.key, "gcs_credentials_file"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->gcs.credentials_file);
               }
               else if (pgmoneta_compare_string(key_info.key, "progress"))
               {
                  pgmoneta_snprintf(buffer, buffer_size, "%s", srv->progress_enabled == 1 ? "on" : (srv->progress_enabled == 0 ? "off" : "inherit"));
               }
               else
               {
                  pgmoneta_log_debug("Unknown server configuration key: %s", key_info.key);
                  return 1;
               }
               break;
            }
         }
         if (!server_found)
         {
            pgmoneta_log_debug("Server '%s' not found", key_info.context);
            return 1;
         }
      }
      break;

      default:
         pgmoneta_log_debug("Unknown section type: %d", key_info.section_type);
         return 1;
   }

   return 0;
}

static void
extract_key_value(char* str, char** key, char** value)
{
   char* equal = NULL;
   char* end = NULL;
   char* ptr = NULL;
   char left[LINE_LENGTH];
   char right[LINE_LENGTH];
   bool start_left = false;
   bool start_right = false;
   int idx = 0;
   int i = 0;
   char c = 0;
   char* k = NULL;
   char* v = NULL;

   *key = NULL;
   *value = NULL;

   memset(left, 0, sizeof(left));
   memset(right, 0, sizeof(right));

   equal = strchr(str, '=');

   if (equal != NULL)
   {
      i = 0;
      while (true)
      {
         ptr = str + i;
         if (ptr != equal)
         {
            c = *(str + i);
            if (c == '\t' || c == ' ' || c == '\"' || c == '\'')
            {
               /* Skip */
            }
            else
            {
               start_left = true;
            }

            if (start_left)
            {
               if (idx < (int)sizeof(left) - 1)
               {
                  left[idx] = c;
                  idx++;
               }
            }
         }
         else
         {
            break;
         }
         i++;
      }

      end = strchr(str, '\n');
      idx = 0;

      for (size_t i = 0; i < strlen(equal); i++)
      {
         ptr = equal + i;
         if (ptr != end)
         {
            c = *(ptr);
            if (c == '=' || c == ' ' || c == '\t' || c == '\"' || c == '\'')
            {
               /* Skip */
            }
            else
            {
               start_right = true;
            }

            if (start_right)
            {
               if (c != '#')
               {
                  if (idx < (int)sizeof(right) - 1)
                  {
                     right[idx] = c;
                     idx++;
                  }
               }
               else
               {
                  break;
               }
            }
         }
         else
         {
            break;
         }
      }

      for (int i = strlen(left); i >= 0; i--)
      {
         if (left[i] == '\t' || left[i] == ' ' || left[i] == '\0' || left[i] == '\"' || left[i] == '\'')
         {
            left[i] = '\0';
         }
         else
         {
            break;
         }
      }

      for (int i = strlen(right); i >= 0; i--)
      {
         if (right[i] == '\t' || right[i] == ' ' || right[i] == '\0' || right[i] == '\r' || right[i] == '\"' || right[i] == '\'')
         {
            right[i] = '\0';
         }
         else
         {
            break;
         }
      }

      k = calloc(1, strlen(left) + 1);

      if (k == NULL)
      {
         goto error;
      }

      v = calloc(1, strlen(right) + 1);

      if (v == NULL)
      {
         goto error;
      }

      memcpy(k, left, strlen(left));
      memcpy(v, right, strlen(right));

      *key = k;
      *value = v;
   }

   return;

error:

   free(k);
   free(v);
}

/**
 * Given a line of text extracts the key part and the value
 * and expands environment variables in the value (like $HOME).
 * Valid lines must have the form <key> = <value>.
 *
 * The key must be unquoted and cannot have any spaces
 * in front of it.
 *
 * The value will be extracted as it is without trailing and leading spaces.
 *
 * Comments on the right side of a value are allowed.
 *
 * Example of valid lines are:
 * <code>
 * foo = bar
 * foo=bar
 * foo=  bar
 * foo = "bar"
 * foo = 'bar'
 * foo = "#bar"
 * foo = '#bar'
 * foo = bar # bar set!
 * foo = bar# bar set!
 * </code>
 *
 * @param str the line of text incoming from the configuration file
 * @param key the pointer to where to store the key extracted from the line
 * @param value the pointer to where to store the value (as it is)
 * @returns 1 if unable to parse the line, 0 if everything is ok
 */
static int
extract_syskey_value(char* str, char** key, char** value)
{
   int c = 0;
   int offset = 0;
   int length = strlen(str);
   int d = length - 1;
   char* k = NULL;
   char* v = NULL;

   // the key does not allow spaces and is whatever is
   // on the left of the '='
   while (str[c] != ' ' && str[c] != '=' && c < length)
   {
      c++;
   }

   if (c >= length)
   {
      goto error;
   }

   for (int i = 0; i < c; i++)
   {
      k = pgmoneta_append_char(k, str[i]);
   }

   while (c < length && (str[c] == ' ' || str[c] == '\t' || str[c] == '=' || str[c] == '\r' || str[c] == '\n'))
   {
      c++;
   }

   // empty value
   if (c == length)
   {
      v = calloc(1, 1); // empty string
      *key = k;
      *value = v;
      return 0;
   }

   offset = c;

   while ((str[d] == ' ' || str[d] == '\t' || str[d] == '\r' || str[d] == '\n') && d > c)
   {
      d--;
   }

   for (int i = offset; i <= d; i++)
   {
      v = pgmoneta_append_char(v, str[i]);
   }

   char* resolved_path = NULL;

   if (pgmoneta_resolve_path(v, &resolved_path))
   {
      free(k);
      free(v);
      free(resolved_path);
      k = NULL;
      v = NULL;
      resolved_path = NULL;
      goto error;
   }

   free(v);
   v = resolved_path;

   *key = k;
   *value = v;
   return 0;

error:
   return 1;
}

static int
as_int(char* str, int* i)
{
   char* endptr;
   long val;

   errno = 0;
   val = strtol(str, &endptr, 10);

   if ((errno == ERANGE && (val == LONG_MAX || val == LONG_MIN)) || (errno != 0 && val == 0))
   {
      goto error;
   }

   if (str == endptr)
   {
      goto error;
   }

   if (*endptr != '\0')
   {
      goto error;
   }

   *i = (int)val;

   return 0;

error:

   errno = 0;

   return 1;
}

static int
as_bool(char* str, bool* b)
{
   if (!strcasecmp(str, "true") || !strcasecmp(str, "on") || !strcasecmp(str, "yes") || !strcasecmp(str, "1"))
   {
      *b = true;
      return 0;
   }

   if (!strcasecmp(str, "false") || !strcasecmp(str, "off") || !strcasecmp(str, "no") || !strcasecmp(str, "0"))
   {
      *b = false;
      return 0;
   }

   return 1;
}

static int
as_logging_type(char* str)
{
   if (!strcasecmp(str, "console"))
   {
      return PGMONETA_LOGGING_TYPE_CONSOLE;
   }

   if (!strcasecmp(str, "file"))
   {
      return PGMONETA_LOGGING_TYPE_FILE;
   }

   if (!strcasecmp(str, "syslog"))
   {
      return PGMONETA_LOGGING_TYPE_SYSLOG;
   }

   return 0;
}

static int
as_logging_level(char* str)
{
   size_t size = 0;
   int debug_level = 1;
   char* debug_value = NULL;

   if (!strncasecmp(str, "debug", strlen("debug")))
   {
      if (strlen(str) > strlen("debug"))
      {
         size = strlen(str) - strlen("debug");
         debug_value = (char*)malloc(size + 1);

         if (debug_value == NULL)
         {
            goto done;
         }

         memset(debug_value, 0, size + 1);
         memcpy(debug_value, str + 5, size);
         if (as_int(debug_value, &debug_level))
         {
            // cannot parse, set it to 1
            debug_level = 1;
         }
         free(debug_value);
      }

      if (debug_level <= 1)
      {
         return PGMONETA_LOGGING_LEVEL_DEBUG1;
      }
      else if (debug_level == 2)
      {
         return PGMONETA_LOGGING_LEVEL_DEBUG2;
      }
      else if (debug_level == 3)
      {
         return PGMONETA_LOGGING_LEVEL_DEBUG3;
      }
      else if (debug_level == 4)
      {
         return PGMONETA_LOGGING_LEVEL_DEBUG4;
      }
      else if (debug_level >= 5)
      {
         return PGMONETA_LOGGING_LEVEL_DEBUG5;
      }
   }

   if (!strcasecmp(str, "info"))
   {
      return PGMONETA_LOGGING_LEVEL_INFO;
   }

   if (!strcasecmp(str, "warn"))
   {
      return PGMONETA_LOGGING_LEVEL_WARN;
   }

   if (!strcasecmp(str, "error"))
   {
      return PGMONETA_LOGGING_LEVEL_ERROR;
   }

   if (!strcasecmp(str, "fatal"))
   {
      return PGMONETA_LOGGING_LEVEL_FATAL;
   }

done:

   return PGMONETA_LOGGING_LEVEL_INFO;
}

static int
as_logging_mode(char* str)
{
   if (!strcasecmp(str, "a") || !strcasecmp(str, "append"))
   {
      return PGMONETA_LOGGING_MODE_APPEND;
   }

   if (!strcasecmp(str, "c") || !strcasecmp(str, "create"))
   {
      return PGMONETA_LOGGING_MODE_CREATE;
   }

   return PGMONETA_LOGGING_MODE_APPEND;
}

static int
as_hugepage(char* str)
{
   if (!strcasecmp(str, "off"))
   {
      return HUGEPAGE_OFF;
   }

   if (!strcasecmp(str, "try"))
   {
      return HUGEPAGE_TRY;
   }

   if (!strcasecmp(str, "on"))
   {
      return HUGEPAGE_ON;
   }

   return HUGEPAGE_OFF;
}

static int
as_direct_io(char* str)
{
   if (!strcasecmp(str, "off"))
   {
      return DIRECT_IO_OFF;
   }

   if (!strcasecmp(str, "auto") || !strcasecmp(str, "try"))
   {
      return DIRECT_IO_AUTO;
   }

   if (!strcasecmp(str, "on"))
   {
      return DIRECT_IO_ON;
   }

   return DIRECT_IO_OFF;
}

static int
as_compression(char* str, int* compression)
{
   if (!strcasecmp(str, "none"))
   {
      *compression = COMPRESSION_NONE;
      return 0;
   }

   if (!strcasecmp(str, "gzip") || !strcasecmp(str, "client-gzip"))
   {
      *compression = COMPRESSION_CLIENT_GZIP;
      return 0;
   }

   if (!strcasecmp(str, "server-gzip"))
   {
      *compression = COMPRESSION_SERVER_GZIP;
      return 0;
   }

   if (!strcasecmp(str, "zstd") || !strcasecmp(str, "client-zstd"))
   {
      *compression = COMPRESSION_CLIENT_ZSTD;
      return 0;
   }

   if (!strcasecmp(str, "server-zstd"))
   {
      *compression = COMPRESSION_SERVER_ZSTD;
      return 0;
   }

   if (!strcasecmp(str, "lz4") || !strcasecmp(str, "client-lz4"))
   {
      *compression = COMPRESSION_CLIENT_LZ4;
      return 0;
   }

   if (!strcasecmp(str, "server-lz4"))
   {
      *compression = COMPRESSION_SERVER_LZ4;
      return 0;
   }

   if (!strcasecmp(str, "bz2") || !strcasecmp(str, "client-bz2") ||
       !strcasecmp(str, "bzip2") || !strcasecmp(str, "client-bzip2"))
   {
      *compression = COMPRESSION_CLIENT_BZIP2;
      return 0;
   }

   return 1;
}

static int
as_retention_value(char* str, int* value)
{
   size_t len = 0;

   while (*str != '\0' && isspace((unsigned char)*str))
   {
      str++;
   }

   len = strlen(str);
   while (len > 0 && isspace((unsigned char)str[len - 1]))
   {
      str[len - 1] = '\0';
      len--;
   }

   // an empty value or a placeholder leaves the field unset
   if (*str == '\0' || pgmoneta_compare_string(str, "X") || pgmoneta_compare_string(str, "x") || pgmoneta_compare_string(str, "-"))
   {
      *value = -1;
      return 0;
   }

   if (as_int(str, value) || *value < 0)
   {
      return 1;
   }

   if (*value == 0)
   {
      *value = -1;
   }

   return 0;
}

static int
as_retention(char* str, int* days, int* weeks, int* months, int* years)
{
   int* fields[] = {days, weeks, months, years};
   int values[] = {-1, -1, -1, -1};
   char* copied_str = NULL;
   char* token = NULL;
   char* next = NULL;

   if (*str == '\0')
   {
      goto error;
   }

   // make a deep copy because the parsing break the input string
   copied_str = (char*)malloc(strlen(str) + 1);

   if (copied_str == NULL)
   {
      goto error;
   }

   memset(copied_str, 0, strlen(str) + 1);
   memcpy(copied_str, str, strlen(str));

   // split on each comma so an empty field keeps its position
   token = copied_str;
   for (int i = 0; i < 4 && token != NULL; i++)
   {
      next = strchr(token, ',');
      if (next != NULL)
      {
         *next = '\0';
         next++;
      }

      if (as_retention_value(token, &values[i]))
      {
         goto error;
      }

      token = next;
   }

   // the format is days, weeks, months, years, so a fifth field, even an empty one, is an error
   if (token != NULL)
   {
      goto error;
   }

   for (int i = 0; i < 4; i++)
   {
      *fields[i] = values[i];
   }

   free(copied_str);
   return 0;
error:
   errno = 0;
   free(copied_str);
   return 1;
}

static int
as_storage_engine(char* str)
{
   int STORAGE_ENGINE_TYPES = STORAGE_ENGINE_NONE;
   char* token = NULL;
   char* delimiter = ",";
   int i = 0, j = 0;
   while (str[i])
   {
      if (str[i] != ' ' && str[i] != '\t')
      {
         str[j++] = str[i];
      }
      i++;
   }
   str[j] = '\0';
   token = strtok(str, delimiter);
   while (token != NULL)
   {
      if (!strcasecmp(token, "local"))
      {
         STORAGE_ENGINE_TYPES |= STORAGE_ENGINE_LOCAL;
      }
      else if (!strcasecmp(token, "ssh"))
      {
         STORAGE_ENGINE_TYPES |= STORAGE_ENGINE_SSH;
      }
      else if (!strcasecmp(token, "s3"))
      {
         STORAGE_ENGINE_TYPES |= STORAGE_ENGINE_S3;
      }
      else if (!strcasecmp(token, "azure"))
      {
         STORAGE_ENGINE_TYPES |= STORAGE_ENGINE_AZURE;
      }
      else if (!strcasecmp(token, "gcs"))
      {
         STORAGE_ENGINE_TYPES |= STORAGE_ENGINE_GCS;
      }
      token = strtok(NULL, delimiter);
   }
   return STORAGE_ENGINE_TYPES;
}

static char*
as_ciphers(char* str)
{
   char* converted = NULL;
   char* ptr = NULL;
   char* result = NULL;

   converted = pgmoneta_remove_whitespace(str);

   if (converted == str)
   {
      char* default_ciphers = NULL;
      pgmoneta_copy_string("aes256-ctr,aes192-ctr,aes128-ctr", &default_ciphers);
      return default_ciphers;
   }

   ptr = strtok(converted, ",");
   while (ptr != NULL)
   {
      if (pgmoneta_compare_string("aes-256-ctr", ptr))
      {
         result = pgmoneta_append(result, "aes256-ctr");
      }
      else if (pgmoneta_compare_string("aes-192-ctr", ptr))
      {
         result = pgmoneta_append(result, "aes192-ctr");
      }
      else if (pgmoneta_compare_string("aes-128-ctr", ptr))
      {
         result = pgmoneta_append(result, "aes128-ctr");
      }
      else if (pgmoneta_compare_string("aes-256-cbc", ptr) || pgmoneta_compare_string("aes-256", ptr))
      {
         result = pgmoneta_append(result, "aes256-cbc");
      }
      else if (pgmoneta_compare_string("aes-192-cbc", ptr) || pgmoneta_compare_string("aes-192", ptr))
      {
         result = pgmoneta_append(result, "aes192-cbc");
      }
      else if (pgmoneta_compare_string("aes-128-cbc", ptr) || pgmoneta_compare_string("aes-128", ptr))
      {
         result = pgmoneta_append(result, "aes128-cbc");
      }
      else if (pgmoneta_compare_string("aes", ptr))
      {
         result = pgmoneta_append(result, "aes256-cbc");
      }
      else
      {
         result = pgmoneta_append(result, ptr);
      }

      ptr = strtok(NULL, ",");
      if (ptr != NULL)
      {
         result = pgmoneta_append(result, ",");
      }
   }

   free(converted);

   return result;
}

/**
 * Utility function to understand the setting for updating
 * the process title.
 *
 * @param str the value obtained by the configuration parsing
 * @param default_policy a value to set when the configuration cannot be
 * understood
 *
 * @return The policy
 */
static unsigned int
as_update_process_title(char* str, unsigned int default_policy)
{
   if (is_empty_string(str))
   {
      return default_policy;
   }

   if (!strncmp(str, "never", MISC_LENGTH) || !strncmp(str, "off", MISC_LENGTH))
   {
      return UPDATE_PROCESS_TITLE_NEVER;
   }
   else if (!strncmp(str, "strict", MISC_LENGTH))
   {
      return UPDATE_PROCESS_TITLE_STRICT;
   }
   else if (!strncmp(str, "minimal", MISC_LENGTH))
   {
      return UPDATE_PROCESS_TITLE_MINIMAL;
   }
   else if (!strncmp(str, "verbose", MISC_LENGTH) || !strncmp(str, "full", MISC_LENGTH))
   {
      return UPDATE_PROCESS_TITLE_VERBOSE;
   }

   // not a valid setting
   return default_policy;
}

/**
 * Parses a string to see if it contains
 * a valid value for log rotation size.
 * Returns 0 if parsing ok, 1 otherwise.
 *
 */
static int
as_logging_rotation_size(char* str, int* size)
{
   return as_bytes(str, size, PGMONETA_LOGGING_ROTATION_DISABLED);
}

/**
 * Parses an age string, providing the resulting value as seconds.
 * An age string is expressed by a number and a suffix that indicates
 * the multiplier. Accepted suffixes, case insensitive, are:
 * - s for seconds
 * - m for minutes
 * - h for hours
 * - d for days
 * - w for weeks
 *
 * The default is expressed in seconds.
 *
 * @param str the value to parse as retrieved from the configuration
 * @param age a pointer to the value that is going to store
 *        the resulting number of seconds
 * @param default_age a value to set when the parsing is unsuccessful
 *
 */
static int
as_seconds(char* str, pgmoneta_time_t* age, pgmoneta_time_t default_age)
{
   int64_t multiplier = 1;
   int index;
   char value[MISC_LENGTH];
   bool multiplier_set = false;
   int64_t i_value = 0;
   char* end = NULL;

   if (is_empty_string(str))
   {
      *age = default_age;
      return 0;
   }

   index = 0;
   for (size_t i = 0; i < strlen(str); i++)
   {
      if (isdigit(str[i]))
      {
         if (index >= (int)sizeof(value) - 1)
         {
            goto error;
         }
         value[index++] = str[i];
      }
      else if (isalpha(str[i]) && multiplier_set)
      {
         // another extra char not allowed
         goto error;
      }
      else if (isalpha(str[i]) && !multiplier_set)
      {
         if (str[i] == 's' || str[i] == 'S')
         {
            multiplier = 1;
            multiplier_set = true;
         }
         else if (str[i] == 'm' || str[i] == 'M')
         {
            multiplier = 60;
            multiplier_set = true;
         }
         else if (str[i] == 'h' || str[i] == 'H')
         {
            multiplier = 3600;
            multiplier_set = true;
         }
         else if (str[i] == 'd' || str[i] == 'D')
         {
            multiplier = 24 * 3600;
            multiplier_set = true;
         }
         else if (str[i] == 'w' || str[i] == 'W')
         {
            multiplier = 7 * 24 * 3600;
            multiplier_set = true;
         }
         else
         {
            // unrecognized suffix
            goto error;
         }
      }
      else
      {
         // do not allow alien chars
         goto error;
      }
   }

   value[index] = '\0';

   errno = 0;
   i_value = strtoll(value, &end, 10);
   if (errno == ERANGE || end == value || *end != '\0')
   {
      goto error;
   }

   // sanity check: the value must be a positive number,
   // and the product must stay within the supported range
   if (i_value < 0 || i_value > INT_MAX / multiplier)
   {
      goto error;
   }

   *age = PGMONETA_TIME_SEC(i_value * multiplier);

   return 0;

error:
   errno = 0;
   *age = default_age;
   return 1;
}

/**
 * Converts a "size string" into the number of bytes.
 *
 * Valid strings have one of the suffixes:
 * - b for bytes (default)
 * - k for kilobytes
 * - m for megabytes
 * - g for gigabytes
 *
 * The default is expressed always as bytes.
 * Uppercase letters work too.
 * If no suffix is specified, the value is expressed as bytes.
 * A 'b' may follow k, m or g (e.g., "2MB").
 * The result must fit in an int, so the largest accepted size
 * is 2147483647 bytes; larger values are rejected.
 *
 * @param str the string to parse (e.g., "2M")
 * @param bytes the value to set as result of the parsing stage
 * @param default_bytes the default value to set when the parsing cannot proceed
 * @return 1 if parsing is unable to understand the string, 0 is parsing is
 *         performed correctly (or almost correctly, e.g., empty string)
 */
static int
as_bytes(char* str, int* bytes, int default_bytes)
{
   char* end = NULL;
   long long value;
   long long multiplier = 1;

   if (is_empty_string(str))
   {
      *bytes = default_bytes;
      return 0;
   }

   // a leading digit rules out signs and whitespace,
   // which strtoll() would otherwise accept
   if (!isdigit((unsigned char)str[0]))
   {
      goto error;
   }

   errno = 0;
   value = strtoll(str, &end, 10);
   if (errno == ERANGE)
   {
      goto error;
   }

   switch (*end)
   {
      case 'K':
      case 'k':
         multiplier = 1024LL;
         end++;
         break;
      case 'M':
      case 'm':
         multiplier = 1024LL * 1024;
         end++;
         break;
      case 'G':
      case 'g':
         multiplier = 1024LL * 1024 * 1024;
         end++;
         break;
      default:
         break;
   }

   if (*end == 'B' || *end == 'b')
   {
      end++;
   }

   if (*end != '\0' || value > INT_MAX / multiplier)
   {
      goto error;
   }

   *bytes = (int)(value * multiplier);
   return 0;

error:
   errno = 0;
   *bytes = default_bytes;
   return 1;
}

static int
as_encryption_mode(char* str, int* encryption)
{
   if (!strcasecmp(str, "none"))
   {
      *encryption = ENCRYPTION_NONE;
      return 0;
   }

   if (!strcasecmp(str, "aes") || !strcasecmp(str, "aes-256") || !strcasecmp(str, "aes-256-gcm"))
   {
      *encryption = ENCRYPTION_AES_256_GCM;
      return 0;
   }

   if (!strcasecmp(str, "aes-192") || !strcasecmp(str, "aes-192-gcm"))
   {
      *encryption = ENCRYPTION_AES_192_GCM;
      return 0;
   }

   if (!strcasecmp(str, "aes-128") || !strcasecmp(str, "aes-128-gcm"))
   {
      *encryption = ENCRYPTION_AES_128_GCM;
      return 0;
   }

   return 1;
}

static int
as_management_encryption(char* str, int* encryption)
{
   if (!strcasecmp(str, "none"))
   {
      *encryption = MANAGEMENT_ENCRYPTION_NONE;
      return 0;
   }

   if (!strcasecmp(str, "aes") || !strcasecmp(str, "aes256") || !strcasecmp(str, "aes-gcm") || !strcasecmp(str, "aes256-gcm"))
   {
      *encryption = MANAGEMENT_ENCRYPTION_AES256_GCM;
      return 0;
   }

   if (!strcasecmp(str, "aes192") || !strcasecmp(str, "aes192-gcm"))
   {
      *encryption = MANAGEMENT_ENCRYPTION_AES192_GCM;
      return 0;
   }

   if (!strcasecmp(str, "aes128") || !strcasecmp(str, "aes128-gcm"))
   {
      *encryption = MANAGEMENT_ENCRYPTION_AES128_GCM;
      return 0;
   }

   return 1;
}

static int
as_management_compression(char* str, int* compression)
{
   if (!strcasecmp(str, "gz"))
   {
      *compression = MANAGEMENT_COMPRESSION_GZIP;
      return 0;
   }

   if (!strcasecmp(str, "zstd"))
   {
      *compression = MANAGEMENT_COMPRESSION_ZSTD;
      return 0;
   }

   if (!strcasecmp(str, "lz4"))
   {
      *compression = MANAGEMENT_COMPRESSION_LZ4;
      return 0;
   }

   if (!strcasecmp(str, "bz2"))
   {
      *compression = MANAGEMENT_COMPRESSION_BZIP2;
      return 0;
   }

   if (!strcasecmp(str, "none"))
   {
      *compression = MANAGEMENT_COMPRESSION_NONE;
      return 0;
   }

   return 1;
}

static int
as_output_format(char* str)
{
   if (!strcasecmp(str, "text"))
   {
      return MANAGEMENT_OUTPUT_FORMAT_TEXT;
   }

   if (!strcasecmp(str, "json"))
   {
      return MANAGEMENT_OUTPUT_FORMAT_JSON;
   }

   if (!strcasecmp(str, "raw"))
   {
      return MANAGEMENT_OUTPUT_FORMAT_RAW;
   }

   warnx("Unknown output format: %s", str);

   return -1;
}

static int
as_create_slot(char* str, int* create_slot)
{
   if (!strcasecmp(str, "true") || !strcasecmp(str, "on") || !strcasecmp(str, "yes") || !strcasecmp(str, "1"))
   {
      *create_slot = CREATE_SLOT_YES;
      return 0;
   }

   if (!strcasecmp(str, "false") || !strcasecmp(str, "off") || !strcasecmp(str, "no") || !strcasecmp(str, "0"))
   {
      *create_slot = CREATE_SLOT_NO;
      return 0;
   }

   *create_slot = CREATE_SLOT_UNDEFINED;

   return 1;
}

static int
as_clustering(char* str, int* c)
{
   if (!strcasecmp(str, "true") || !strcasecmp(str, "on") || !strcasecmp(str, "yes") || !strcasecmp(str, "1"))
   {
      *c = CLUSTERING_YES;
      return 0;
   }

   if (!strcasecmp(str, "false") || !strcasecmp(str, "off") || !strcasecmp(str, "no") || !strcasecmp(str, "0"))
   {
      *c = CLUSTERING_NO;
      return 0;
   }

   *c = CLUSTERING_UNKNOWN;

   return 1;
}

static char*
get_retention_string(int rt_days, int rt_weeks, int rt_months, int rt_year)
{
   char* retention = NULL;

   if (rt_days > 0)
   {
      retention = pgmoneta_append_int(retention, rt_days);
      retention = pgmoneta_append_char(retention, ',');
   }
   else
   {
      retention = pgmoneta_append(retention, "-,");
   }
   if (rt_weeks > 0)
   {
      retention = pgmoneta_append_int(retention, rt_weeks);
      retention = pgmoneta_append_char(retention, ',');
   }
   else
   {
      retention = pgmoneta_append(retention, "-,");
   }
   if (rt_months > 0)
   {
      retention = pgmoneta_append_int(retention, rt_months);
      retention = pgmoneta_append_char(retention, ',');
   }
   else
   {
      retention = pgmoneta_append(retention, "-,");
   }
   if (rt_year > 0)
   {
      retention = pgmoneta_append_int(retention, rt_year);
   }
   else
   {
      retention = pgmoneta_append(retention, "-");
   }

   return retention;
}

static bool
transfer_configuration(struct main_configuration* config, struct main_configuration* reload)
{
   bool changed = false;

#ifdef HAVE_SYSTEMD
   sd_notify(0, "RELOADING=1");
#endif

   if (restart_string("host", config->host, reload->host))
   {
      changed = true;
   }
   config->metrics = reload->metrics;
   config->console = reload->console;

   if (restart_time("metrics_cache_max_age", config->metrics_cache_max_age, reload->metrics_cache_max_age, false))
   {
      changed = true;
   }

   memcpy(&config->metrics_cache_max_age, &reload->metrics_cache_max_age, sizeof(config->metrics_cache_max_age));
   if (restart_int("metrics_cache_max_size", config->metrics_cache_max_size, reload->metrics_cache_max_size))
   {
      changed = true;
   }
   config->management = reload->management;
   if (restart_string("base_dir", config->base_dir, reload->base_dir))
   {
      changed = true;
   }
   config->create_slot = reload->create_slot;
   config->compression_type = reload->compression_type;
   config->compression_level = reload->compression_level;
   if (restart_string("workspace", config->workspace, reload->workspace))
   {
      changed = true;
   }
   config->retention_days = reload->retention_days;
   config->retention_weeks = reload->retention_weeks;
   config->retention_months = reload->retention_months;
   config->retention_years = reload->retention_years;
   if (restart_int("retention_interval", config->retention_interval, reload->retention_interval))
   {
      changed = true;
   }
   if (restart_int("log_type", config->common.log_type, reload->common.log_type))
   {
      changed = true;
   }
   config->common.log_level = reload->common.log_level;

   if (restart_time("verification", config->verification, reload->verification, true))
   {
      changed = true;
   }

   if (strncmp(config->common.log_path, reload->common.log_path, MISC_LENGTH) ||
       config->common.log_rotation_size != reload->common.log_rotation_size ||
       pgmoneta_time_convert(config->common.log_rotation_age, FORMAT_TIME_S) != pgmoneta_time_convert(reload->common.log_rotation_age, FORMAT_TIME_S) ||
       config->common.log_mode != reload->common.log_mode)
   {
      pgmoneta_log_debug("Log restart triggered!");
      pgmoneta_stop_logging();
      config->common.log_rotation_size = reload->common.log_rotation_size;
      config->common.log_rotation_age = reload->common.log_rotation_age;
      config->common.log_mode = reload->common.log_mode;
      memcpy(config->common.log_line_prefix, reload->common.log_line_prefix, MISC_LENGTH);
      memcpy(config->common.log_path, reload->common.log_path, MISC_LENGTH);
      pgmoneta_start_logging();
   }

   if (restart_bool("tls", config->tls, reload->tls))
   {
      changed = true;
   }
   if (restart_string("tls_cert_file", config->tls_cert_file, reload->tls_cert_file))
   {
      changed = true;
   }
   if (restart_string("tls_key_file", config->tls_key_file, reload->tls_key_file))
   {
      changed = true;
   }
   if (restart_string("tls_ca_file", config->tls_ca_file, reload->tls_ca_file))
   {
      changed = true;
   }
   if (restart_string("metrics_cert_file", config->metrics_cert_file, reload->metrics_cert_file))
   {
      changed = true;
   }
   if (restart_string("metrics_key_file", config->metrics_key_file, reload->metrics_key_file))
   {
      changed = true;
   }
   if (restart_string("metrics_ca_file", config->metrics_ca_file, reload->metrics_ca_file))
   {
      changed = true;
   }

   if (restart_int("clustering", config->clustering, reload->clustering))
   {
      changed = true;
   }
   if (restart_string("clustering_id", config->clustering_id, reload->clustering_id))
   {
      changed = true;
   }
   if (restart_string("clustering_nodes", config->clustering_nodes, reload->clustering_nodes))
   {
      changed = true;
   }
   if (restart_string("clustering_base_dir", config->clustering_base_dir, reload->clustering_base_dir))
   {
      changed = true;
   }

   if (restart_time("blocking_timeout", config->blocking_timeout, reload->blocking_timeout, false))
   {
      changed = true;
   }

   memcpy(&config->blocking_timeout, &reload->blocking_timeout, sizeof(config->blocking_timeout));

   if (restart_time("authentication_timeout", config->authentication_timeout, reload->authentication_timeout, false))
   {
      changed = true;
   }

   memcpy(&config->authentication_timeout, &reload->authentication_timeout, sizeof(config->authentication_timeout));

   if (strcmp("", reload->pidfile))
   {
      restart_string("pidfile", config->pidfile, reload->pidfile);
   }

   if (restart_string("libev", config->libev, reload->libev))
   {
      changed = true;
   }
   config->common.keep_alive = reload->common.keep_alive;
   config->common.nodelay = reload->common.nodelay;
   config->common.non_blocking = reload->common.non_blocking;
   config->backlog = reload->backlog;
   if (restart_int("hugepage", config->hugepage, reload->hugepage))
   {
      changed = true;
   }
   if (restart_int("update_process_title", config->update_process_title, reload->update_process_title))
   {
      changed = true;
   }
   if (restart_string("unix_socket_dir", config->common.unix_socket_dir, reload->common.unix_socket_dir))
   {
      changed = true;
   }

   for (int i = 0; i < NUMBER_OF_SERVERS; i++)
   {
      if (copy_server(&config->common.servers[i], &reload->common.servers[i]))
      {
         changed = true;
      }
   }
   if (restart_int("number_of_servers", config->common.number_of_servers, reload->common.number_of_servers))
   {
      changed = true;
   }

   for (int i = 0; i < NUMBER_OF_USERS; i++)
   {
      copy_user(&config->common.users[i], &reload->common.users[i]);
   }
   config->common.number_of_users = reload->common.number_of_users;

   for (int i = 0; i < NUMBER_OF_ADMINS; i++)
   {
      copy_user(&config->common.admins[i], &reload->common.admins[i]);
   }
   config->common.number_of_admins = reload->common.number_of_admins;

   config->workers = reload->workers;
   config->progress = reload->progress;
   config->max_rate = reload->max_rate;

   /* prometheus */
   atomic_init(&config->common.prometheus.logging_info, 0);
   atomic_init(&config->common.prometheus.logging_warn, 0);
   atomic_init(&config->common.prometheus.logging_error, 0);
   atomic_init(&config->common.prometheus.logging_fatal, 0);

#ifdef HAVE_SYSTEMD
   sd_notify(0, "READY=1");
#endif

   return changed;
}

static int
copy_server(struct server* dst, struct server* src)
{
   bool changed = false;

   if (restart_string("name", &dst->name[0], &src->name[0]))
   {
      changed = true;
   }
   if (restart_string("host", &dst->host[0], &src->host[0]))
   {
      changed = true;
   }
   if (restart_int("port", dst->port, src->port))
   {
      changed = true;
   }
   if (restart_string("username", &dst->username[0], &src->username[0]))
   {
      changed = true;
   }
   if (restart_string("workspace", &dst->workspace[0], &src->workspace[0]))
   {
      changed = true;
   }
   dst->create_slot = src->create_slot;
   if (restart_string("wal_slot", &dst->wal_slot[0], &src->wal_slot[0]))
   {
      changed = true;
   }
   if (restart_string("follow", &dst->follow[0], &src->follow[0]))
   {
      changed = true;
   }
   if (restart_string("wal_shipping", &dst->wal_shipping[0], &src->wal_shipping[0]))
   {
      changed = true;
   }
   if (restart_int("s3_port", dst->s3.port, src->s3.port) ||
       restart_bool("s3_use_tls", dst->s3.use_tls, src->s3.use_tls) ||
       restart_string("s3_storage_class", dst->s3.storage_class,
                      src->s3.storage_class) ||
       restart_string("s3_endpoint", dst->s3.endpoint, src->s3.endpoint) ||
       restart_string("s3_region", dst->s3.region, src->s3.region) ||
       restart_string("s3_access_key_id", dst->s3.access_key_id,
                      src->s3.access_key_id) ||
       restart_string("s3_secret_access_key", dst->s3.secret_access_key,
                      src->s3.secret_access_key) ||
       restart_string("s3_bucket", dst->s3.bucket, src->s3.bucket) ||
       restart_string("s3_base_dir", dst->s3.base_dir, src->s3.base_dir))
   {
      changed = true;
   }
   if (restart_int("gcs_port", dst->gcs.port, src->gcs.port) ||
       restart_bool("gcs_use_tls", dst->gcs.use_tls, src->gcs.use_tls) ||
       restart_string("gcs_endpoint", dst->gcs.endpoint, src->gcs.endpoint) ||
       restart_string("gcs_bucket", dst->gcs.bucket, src->gcs.bucket) ||
       restart_string("gcs_base_dir", dst->gcs.base_dir, src->gcs.base_dir) ||
       restart_string("gcs_credentials_file", dst->gcs.credentials_file,
                      src->gcs.credentials_file))
   {
      changed = true;
   }

   dst->number_of_hot_standbys = src->number_of_hot_standbys;
   for (int i = 0; i < src->number_of_hot_standbys; i++)
   {
      memcpy(&dst->hot_standby[i][0], &src->hot_standby[i][0], MAX_PATH);
   }
   for (int i = 0; i < src->number_of_hot_standbys; i++)
   {
      memcpy(&dst->hot_standby_overrides[i][0], &src->hot_standby_overrides[i][0], MAX_PATH);
   }
   for (int i = 0; i < src->number_of_hot_standbys; i++)
   {
      memcpy(&dst->hot_standby_tablespaces[i][0], &src->hot_standby_tablespaces[i][0], MAX_PATH);
   }
   /* dst->cur_timeline = src->cur_timeline; */
   dst->retention_days = src->retention_days;
   dst->retention_weeks = src->retention_weeks;
   dst->retention_months = src->retention_months;
   dst->retention_years = src->retention_years;
   /* dst->backup = src->backup; */
   /* dst->delete = src->delete; */
   /* dst->wal_streaming = src->wal_streaming; */
   /* dst->valid = src->valid; */
   /* memcpy(&dst->current_wal_filename[0], &src->current_wal_filename[0], MISC_LENGTH); */
   /* memcpy(&dst->current_wal_lsn[0], &src->current_wal_lsn[0], MISC_LENGTH); */
   dst->workers = src->workers;
   dst->progress_enabled = src->progress_enabled;
   dst->max_rate = src->max_rate;

   if (restart_string("tls_cert_file", dst->tls_cert_file, src->tls_cert_file))
   {
      changed = true;
   }
   if (restart_string("tls_key_file", dst->tls_key_file, src->tls_key_file))
   {
      changed = true;
   }
   if (restart_string("tls_ca_file", dst->tls_ca_file, src->tls_ca_file))
   {
      changed = true;
   }

   if (restart_int("clustering", dst->clustering, src->clustering))
   {
      changed = true;
   }

   dst->number_of_extra = src->number_of_extra;
   for (int i = 0; i < MAX_EXTRA; i++)
   {
      memcpy(dst->extra[i], src->extra[i], MAX_EXTRA_PATH);
   }

   if (changed)
   {
      return 1;
   }

   return 0;
}

static void
copy_user(struct user* dst, struct user* src)
{
   memcpy(&dst->username[0], &src->username[0], MAX_USERNAME_LENGTH);
   memcpy(&dst->password[0], &src->password[0], MAX_PASSWORD_LENGTH);
}

static int
restart_bool(char* name, bool e, bool n)
{
   if (e != n)
   {
      pgmoneta_log_info("Restart required for %s - Existing %s New %s", name, e ? "true" : "false", n ? "true" : "false");
      return 1;
   }

   return 0;
}

static int
restart_int(char* name, int e, int n)
{
   if (e != n)
   {
      pgmoneta_log_info("Restart required for %s - Existing %d New %d", name, e, n);
      return 1;
   }

   return 0;
}

static int
restart_string(char* name, char* e, char* n)
{
   if (strcmp(e, n))
   {
      pgmoneta_log_info("Restart required for %s - Existing %s New %s", name, e, n);
      return 1;
   }

   return 0;
}

static int
restart_time(char* name, pgmoneta_time_t e, pgmoneta_time_t n, bool requires_restart)
{
   int64_t old_time = pgmoneta_time_convert(e, FORMAT_TIME_S);
   int64_t new_time = pgmoneta_time_convert(n, FORMAT_TIME_S);

   if (old_time != new_time)
   {
      if (requires_restart)
      {
         pgmoneta_log_info("Restart required for %s - Existing %" PRId64 " New %" PRId64, name, old_time, new_time);
         return 1;
      }
      else
      {
         pgmoneta_log_debug("Reloaded %s - Existing %" PRId64 " New %" PRId64, name, old_time, new_time);
         return 0;
      }
   }

   return 0;
}

static bool
is_empty_string(char* s)
{
   if (s == NULL)
   {
      return true;
   }

   if (pgmoneta_compare_string(s, ""))
   {
      return true;
   }

   for (size_t i = 0; i < strlen(s); i++)
   {
      if (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')
      {
         /* Ok */
      }
      else
      {
         return false;
      }
   }

   return true;
}

static int
remove_leading_whitespace_and_comments(char* s, char** trimmed_line)
{
   char* result = NULL;
   int trimmed_length = 0;
   bool seen_non_whitespace = false;

   if (trimmed_line == NULL)
   {
      return 1;
   }

   while (*s != '\0' && isspace((unsigned char)*s))
   {
      s++;
   }

   while (*s != '\0')
   {
      if (*s == ';' || *s == '#')
      {
         break;
      }

      result = pgmoneta_append_char(result, *s);
      if (result == NULL)
      {
         goto error;
      }
      trimmed_length++;

      if (!isspace((unsigned char)*s))
      {
         seen_non_whitespace = true;
      }

      s++;
   }

   if (result != NULL)
   {
      while (trimmed_length > 0 && isspace((unsigned char)result[trimmed_length - 1]))
      {
         trimmed_length--;
      }
      result[trimmed_length] = '\0';
   }
   else
   {
      result = pgmoneta_append(result, "");
      if (result == NULL)
      {
         goto error;
      }
   }

   if (!seen_non_whitespace)
   {
      result[0] = '\0';
   }

   *trimmed_line = result;

   return 0;

error:
   free(result);
   *trimmed_line = NULL;
   return 1;
}

static void
split_extra(char* extra, char res[MAX_EXTRA][MAX_EXTRA_PATH], int* count)
{
   int i = 0;
   char temp[DEFAULT_BUFFER_SIZE];
   char* token;
   char* trimmed_token;

   strcpy(temp, extra);
   token = strtok(temp, ",");

   while (token != NULL)
   {
      // trim_spaces(token);
      trimmed_token = pgmoneta_remove_whitespace(token);
      strcpy(res[i], trimmed_token);
      free(trimmed_token);
      token = strtok(NULL, ",");
      i++;
   }

   *count = i;
}
