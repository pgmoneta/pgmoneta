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
 *
 */

#include <pgmoneta.h>
#include <aes.h>
#include <configuration.h>
#include <security.h>
#include <tscommon.h>
#include <prometheus.h>
#include <utils.h>
#include <mctf.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

static char* scrape_alerts(struct main_configuration* config, const char* path);
static int create_alert_backup(char* directory, char* label, bool valid);

/* Exercise the real HTTP handler in a child: it exits after serving a request. */
static char*
scrape_alerts(struct main_configuration* config, const char* path)
{
   int sockets[2];
   pid_t child;
   int status;
   ssize_t n;
   char buffer[4096];
   char* response = NULL;
   struct timeval timeout = {.tv_sec = 10};
   char request[128];
   int request_length = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);

   if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets))
   {
      return NULL;
   }
   fflush(NULL);
   child = fork();
   if (child == 0)
   {
      size_t cache_size = 0;

      close(sockets[0]);
      shmem = config;
      if (pgmoneta_init_prometheus_cache(&cache_size, &prometheus_cache_shmem))
      {
         _exit(1);
      }
      alarm(10);
      pgmoneta_prometheus(NULL, sockets[1]);
      _exit(1);
   }
   close(sockets[1]);
   if (child < 0)
   {
      close(sockets[0]);
      return NULL;
   }
   setsockopt(sockets[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
   if (write(sockets[0], request, request_length) != request_length)
   {
      goto error;
   }
   while ((n = read(sockets[0], buffer, sizeof(buffer) - 1)) > 0)
   {
      buffer[n] = '\0';
      response = pgmoneta_append(response, buffer);
   }
   if (n < 0)
   {
      goto error;
   }
   close(sockets[0]);
   while (waitpid(child, &status, 0) < 0)
   {
      if (errno != EINTR)
      {
         free(response);
         return NULL;
      }
   }
   if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
   {
      free(response);
      return NULL;
   }
   return response;
error:
   close(sockets[0]);
   kill(child, SIGKILL);
   while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
   {
   }
   free(response);
   return NULL;
}

static int
create_alert_backup(char* directory, char* label, bool valid)
{
   char path[MAX_PATH];
   FILE* file;

   snprintf(path, sizeof(path), "%s/primary/backup/%s", directory, label);
   if (pgmoneta_mkdir(path))
   {
      return 1;
   }
   snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.info", directory, label);
   file = fopen(path, "w");
   if (file == NULL)
   {
      return 1;
   }
   fprintf(file, "STATUS=%d\nLABEL=%s\n", valid ? 1 : 0, label);
   fclose(file);
   snprintf(path, sizeof(path), "%s/primary/backup/%s/backup.sha512", directory, label);
   file = fopen(path, "w");
   if (file == NULL)
   {
      return 1;
   }
   fclose(file);
   return 0;
}

MCTF_TEST(test_prometheus_alert_endpoint)
{
   struct main_configuration* config = NULL;
   char directory[] = "/tmp/pgmoneta-alerts-XXXXXX";
   char path[MAX_PATH];
   char label[32];
   char* response = NULL;
   time_t now = time(NULL);
   struct tm timestamp;
   struct statvfs disk;
   char disk_sample[160];
   const char* alert_names[] = {"server_down", "wal_streaming_down", "no_valid_backup",
                                "backup_stale", "disk_space_critical"};
   bool created = false;

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   pgmoneta_init_main_configuration(config);
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "mkdtemp failed");
   created = true;
   snprintf(config->base_dir, sizeof(config->base_dir), "%s", directory);
   config->common.number_of_servers = 1;
   snprintf(config->common.servers[0].name, MISC_LENGTH, "primary");
   config->retention_days = 30;
   config->backup_max_age = PGMONETA_TIME_DAY(1);
   config->common.servers[0].cur_timeline = 1;
   snprintf(path, sizeof(path), "%s/primary/backup", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "backup directory failed");
   snprintf(path, sizeof(path), "%s/primary/wal", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "WAL directory failed");
   MCTF_ASSERT_INT_EQ(statvfs(path, &disk), 0, cleanup, "filesystem statistics unavailable");
   MCTF_ASSERT(disk.f_blocks > 0, cleanup, "filesystem block count is zero");
   snprintf(disk_sample, sizeof(disk_sample),
            "pgmoneta_alert_disk_space_critical{server=\"primary\",alert=\"disk_space_critical\",type=\"state\"} %d",
            (long double)disk.f_bavail / disk.f_blocks < 0.1L ? 1 : 0);

   response = scrape_alerts(config, "/");
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "home page request failed");
   for (size_t i = 0; i < sizeof(alert_names) / sizeof(alert_names[0]); i++)
   {
      char heading[128];
      snprintf(heading, sizeof(heading), "<h2>pgmoneta_alert_%s</h2>", alert_names[i]);
      MCTF_ASSERT(strstr(response, heading) != NULL, cleanup, "alert documentation missing");
   }
   free(response);
   response = NULL;

   localtime_r(&now, &timestamp);
   strftime(label, sizeof(label), "%Y%m%d%H%M%S", &timestamp);
   MCTF_ASSERT_INT_EQ(create_alert_backup(directory, label, false), 0, cleanup, "invalid backup fixture failed");
   response = scrape_alerts(config, "/metrics");
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_server_down{server=\"primary\",alert=\"server_down\",type=\"state\"} 1") != NULL, cleanup, "server-down alert missing");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_wal_streaming_down{server=\"primary\",alert=\"wal_streaming_down\",type=\"state\"} 1") != NULL, cleanup, "streaming alert missing");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_no_valid_backup{server=\"primary\",alert=\"no_valid_backup\",type=\"state\"} 1") != NULL, cleanup, "missing backup not reported");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 1") != NULL, cleanup, "missing backup not stale");
   MCTF_ASSERT(strstr(response, disk_sample) != NULL, cleanup, "disk sample missing or incorrect");
   free(response);
   response = NULL;
   now -= 2 * 86400;
   localtime_r(&now, &timestamp);
   strftime(label, sizeof(label), "%Y%m%d%H%M%S", &timestamp);
   MCTF_ASSERT_INT_EQ(create_alert_backup(directory, label, true), 0, cleanup, "old backup fixture failed");
   response = scrape_alerts(config, "/metrics");
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "old backup scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 1") != NULL, cleanup, "newer invalid backup masked stale valid backup");
   free(response);
   response = NULL;

   now += 2 * 86400 - 60;
   localtime_r(&now, &timestamp);
   strftime(label, sizeof(label), "%Y%m%d%H%M%S", &timestamp);
   MCTF_ASSERT_INT_EQ(create_alert_backup(directory, label, true), 0, cleanup, "fresh backup fixture failed");
   config->common.servers[0].online = true;
   config->common.servers[0].wal_streaming = getpid();
   config->common.number_of_servers = 2;
   snprintf(config->common.servers[1].name, MISC_LENGTH, "replica");
   snprintf(config->common.servers[1].follow, MISC_LENGTH, "primary");
   config->common.servers[1].online = true;
   config->common.servers[1].cur_timeline = 1;
   snprintf(path, sizeof(path), "%s/replica/backup", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "replica backup directory failed");
   snprintf(path, sizeof(path), "%s/replica/wal", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "replica WAL directory failed");
   response = scrape_alerts(config, "/metrics");
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "healthy scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_no_valid_backup{server=\"primary\",alert=\"no_valid_backup\",type=\"state\"} 0") != NULL, cleanup, "valid backup not recognized");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 0") != NULL, cleanup, "old backup masked newest valid backup");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_server_down{server=\"primary\",alert=\"server_down\",type=\"state\"} 0") != NULL, cleanup, "online server reported down");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_wal_streaming_down{server=\"primary\",alert=\"wal_streaming_down\",type=\"state\"} 0") != NULL, cleanup, "active receiver reported down");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_wal_streaming_down{server=\"replica\"") == NULL, cleanup, "follower has a WAL streaming alert");
cleanup:
   free(response);
   if (created)
      pgmoneta_delete_directory(directory);
   free(config);
   MCTF_FINISH();
}

MCTF_TEST(test_prometheus_backup_max_age_configuration)
{
   struct main_configuration* config = NULL;
   struct test_encryption_env env = {0};
   void* original_shmem = shmem;
   char directory[] = "/tmp/pgmoneta-alert-config-XXXXXX";
   char* master_key = NULL;
   unsigned char* salt = NULL;
   char* ciphertext = NULL;
   char* encoded = NULL;
   size_t key_size = 0;
   size_t salt_size = 0;
   size_t encoded_size = 0;
   int ciphertext_size = 0;
   bool restart = true;
   bool created = false;
   bool env_started = false;
   FILE* file = NULL;

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   pgmoneta_init_main_configuration(config);
   MCTF_ASSERT_INT_EQ(pgmoneta_time_convert(config->backup_max_age, FORMAT_TIME_S), 86400, cleanup, "default freshness threshold");
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "configuration directory failed");
   created = true;
   shmem = config;
   env_started = true;
   MCTF_ASSERT_INT_EQ(pgmoneta_test_setup_encryption_env(&env), 0, cleanup, "test credentials setup failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_get_master_key(&master_key, &key_size, &salt, &salt_size), 0, cleanup, "test master key missing");
   MCTF_ASSERT_INT_EQ(pgmoneta_encrypt("test-password", master_key, key_size, &ciphertext, &ciphertext_size, ENCRYPTION_AES_256_GCM),
                      0, cleanup, "test user password encryption failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_base64_encode(ciphertext, ciphertext_size, &encoded, &encoded_size), 0, cleanup, "test user encoding failed");
   snprintf(config->common.users_path, sizeof(config->common.users_path), "%s/users.conf", directory);
   file = fopen(config->common.users_path, "w");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "users file failed");
   fprintf(file, "test:%s\n", encoded);
   fclose(file);
   file = NULL;

   snprintf(config->common.configuration_path, sizeof(config->common.configuration_path), "%s/pgmoneta.conf", directory);
   file = fopen(config->common.configuration_path, "w+");
   MCTF_ASSERT_PTR_NONNULL(file, cleanup, "configuration file failed");
   fprintf(file, "[pgmoneta]\nbackup_max_age = 24h\nhost = localhost\nunix_socket_dir = %s\nbase_dir = %s\n"
                 "[primary]\nhost = localhost\nport = 5432\nuser = test\nwal_slot = test_slot\n",
           directory, directory);
   MCTF_ASSERT_INT_EQ(fflush(file), 0, cleanup, "configuration flush failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_read_main_configuration(config, config->common.configuration_path),
                      0, cleanup, "initial configuration read failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_validate_main_configuration(config), 0, cleanup, "initial configuration invalid");
   MCTF_ASSERT_INT_EQ(fseek(file, 0, SEEK_SET), 0, cleanup, "configuration seek failed");
   MCTF_ASSERT(fputs("[pgmoneta]\nbackup_max_age = 36h\n", file) >= 0, cleanup, "configuration update failed");
   fclose(file);
   file = NULL;

   MCTF_ASSERT_INT_EQ(pgmoneta_reload_configuration(&restart), 0, cleanup, "configuration reload failed");
   MCTF_ASSERT(!restart, cleanup, "backup_max_age unexpectedly requires a restart");
   MCTF_ASSERT_INT_EQ(pgmoneta_time_convert(config->backup_max_age, FORMAT_TIME_S), 36 * 3600, cleanup, "reloaded freshness threshold missing");

cleanup:
   if (file != NULL)
   {
      fclose(file);
   }
   if (env_started)
   {
      pgmoneta_test_teardown_encryption_env(&env);
   }
   shmem = original_shmem;
   if (created)
   {
      pgmoneta_delete_directory(directory);
   }
   free(master_key);
   free(salt);
   free(ciphertext);
   free(encoded);
   free(config);
   MCTF_FINISH();
}
