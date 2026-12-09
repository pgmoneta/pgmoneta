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
#include <configuration.h>
#include <prometheus.h>
#include <utils.h>
#include <mctf.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static char* scrape_alerts(struct main_configuration* config);
static int create_alert_backup(char* directory, char* label, bool valid);

/* Exercise the real HTTP handler in a child: it exits after serving a request. */
static char*
scrape_alerts(struct main_configuration* config)
{
   int sockets[2];
   pid_t child;
   int status;
   ssize_t n;
   char buffer[4096];
   char* response = NULL;
   struct timeval timeout = {.tv_sec = 10};
   char request[] = "GET /metrics HTTP/1.1\r\nHost: localhost\r\n\r\n";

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
   if (write(sockets[0], request, sizeof(request) - 1) != sizeof(request) - 1)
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
   response = scrape_alerts(config);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_server_down{server=\"primary\",alert=\"server_down\",type=\"state\"} 1") != NULL, cleanup, "server-down alert missing");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_wal_streaming_down{server=\"primary\",alert=\"wal_streaming_down\",type=\"state\"} 1") != NULL, cleanup, "streaming alert missing");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_no_valid_backup{server=\"primary\",alert=\"no_valid_backup\",type=\"state\"} 1") != NULL, cleanup, "missing backup not reported");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 1") != NULL, cleanup, "missing backup not stale");
   MCTF_ASSERT(strstr(response, "# TYPE pgmoneta_alert_disk_space_critical gauge") != NULL, cleanup, "disk gauge missing");
   free(response);
   response = NULL;
   localtime_r(&now, &timestamp);
   strftime(label, sizeof(label), "%Y%m%d%H%M%S", &timestamp);
   MCTF_ASSERT_INT_EQ(create_alert_backup(directory, label, true), 0, cleanup, "backup fixture failed");
   config->common.servers[0].online = true;
   config->common.servers[0].wal_streaming = getpid();
   response = scrape_alerts(config);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "healthy scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_no_valid_backup{server=\"primary\",alert=\"no_valid_backup\",type=\"state\"} 0") != NULL, cleanup, "valid backup not recognized");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 0") != NULL, cleanup, "fresh compact timestamp misread");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_server_down{server=\"primary\",alert=\"server_down\",type=\"state\"} 0") != NULL, cleanup, "online server reported down");
   free(response);
   response = NULL;
   snprintf(path, sizeof(path), "%s/primary/backup/%s", directory, label);
   MCTF_ASSERT_INT_EQ(pgmoneta_delete_directory(path), 0, cleanup, "fixture removal failed");
   now -= 2 * 86400;
   localtime_r(&now, &timestamp);
   strftime(label, sizeof(label), "%Y%m%d%H%M%S", &timestamp);
   MCTF_ASSERT_INT_EQ(create_alert_backup(directory, label, true), 0, cleanup, "old backup fixture failed");
   response = scrape_alerts(config);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "old backup scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 1") != NULL, cleanup, "old backup not stale");
   free(response);
   config->backup_max_age = PGMONETA_TIME_DAY(3);
   config->retention_days = 0;
   config->retention_weeks = 0;
   config->retention_months = 0;
   config->retention_years = 0;
   response = scrape_alerts(config);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "no-retention scrape failed");
   MCTF_ASSERT(strstr(response, "pgmoneta_alert_backup_stale{server=\"primary\",alert=\"backup_stale\",type=\"state\"} 0") != NULL, cleanup, "freshness threshold depends on retention");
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
   char path[] = "/tmp/pgmoneta-alert-config-XXXXXX";
   int fd = -1;
   const char contents[] = "[pgmoneta]\nbackup_max_age = 36h\n";

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   pgmoneta_init_main_configuration(config);
   MCTF_ASSERT_INT_EQ(pgmoneta_time_convert(config->backup_max_age, FORMAT_TIME_S), 86400, cleanup, "default freshness threshold");
   fd = mkstemp(path);
   MCTF_ASSERT(fd >= 0, cleanup, "configuration fixture failed");
   MCTF_ASSERT_INT_EQ(write(fd, contents, sizeof(contents) - 1), sizeof(contents) - 1, cleanup, "configuration write failed");
   close(fd);
   fd = -1;
   MCTF_ASSERT_INT_EQ(pgmoneta_read_main_configuration(config, path), 0, cleanup, "configuration read failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_time_convert(config->backup_max_age, FORMAT_TIME_S), 36 * 3600, cleanup, "custom freshness threshold");
cleanup:
   if (fd >= 0)
      close(fd);
   unlink(path);
   free(config);
   MCTF_FINISH();
}
