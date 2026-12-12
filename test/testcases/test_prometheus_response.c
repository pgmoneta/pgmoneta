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
#include <shmem.h>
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

static char* scrape_metrics(struct main_configuration* config, void* cache);

/* Exercise the real HTTP handler in a child: it exits after serving a request. */
static char*
scrape_metrics(struct main_configuration* config, void* cache)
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
      prometheus_cache_shmem = cache;
      if (cache == NULL && pgmoneta_init_prometheus_cache(&cache_size, &prometheus_cache_shmem))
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

MCTF_TEST(test_metrics_response_cache)
{
   struct main_configuration* config = NULL;
   void* saved_shmem = shmem;
   void* cache = NULL;
   size_t cache_size = 0;
   char directory[] = "/tmp/pgmoneta-metrics-XXXXXX";
   char path[MAX_PATH];
   char* response = NULL;
   char* cached_response = NULL;
   bool created = false;

   config = calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "configuration allocation failed");
   pgmoneta_init_main_configuration(config);
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(directory), cleanup, "mkdtemp failed");
   created = true;
   pgmoneta_snprintf(config->base_dir, sizeof(config->base_dir), "%s", directory);
   config->common.number_of_servers = 1;
   pgmoneta_snprintf(config->common.servers[0].name, MISC_LENGTH, "primary");
   config->common.servers[0].cur_timeline = 1;
   pgmoneta_snprintf(path, sizeof(path), "%s/primary/backup", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "backup directory failed");
   pgmoneta_snprintf(path, sizeof(path), "%s/primary/wal", directory);
   MCTF_ASSERT_INT_EQ(pgmoneta_mkdir(path), 0, cleanup, "WAL directory failed");

   response = scrape_metrics(config, NULL);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "uncached scrape failed");
   MCTF_ASSERT(strncmp(response, "HTTP/1.1 200 OK\r\n", 17) == 0, cleanup, "HTTP status missing");
   MCTF_ASSERT(strstr(response + 1, "HTTP/1.1") == NULL, cleanup, "duplicate HTTP response");
   MCTF_ASSERT(strlen(response) >= 5 && strcmp(response + strlen(response) - 5, "0\r\n\r\n") == 0,
               cleanup, "data after chunked response terminator");
   free(response);
   response = NULL;

   config->metrics = 5001;
   config->metrics_cache_max_age = PGMONETA_TIME_SEC(60);
   shmem = config;
   MCTF_ASSERT_INT_EQ(pgmoneta_init_prometheus_cache(&cache_size, &cache), 0, cleanup, "cache allocation failed");
   shmem = saved_shmem;
   response = scrape_metrics(config, cache);
   MCTF_ASSERT_PTR_NONNULL(response, cleanup, "cache miss scrape failed");
   config->common.servers[0].online = true;
   cached_response = scrape_metrics(config, cache);
   MCTF_ASSERT_PTR_NONNULL(cached_response, cleanup, "cache hit scrape failed");
   MCTF_ASSERT(strcmp(response, cached_response) == 0, cleanup, "cached response changed");
cleanup:
   shmem = saved_shmem;
   if (cache != NULL)
      pgmoneta_destroy_shared_memory(cache, cache_size);
   free(cached_response);
   free(response);
   if (created)
      pgmoneta_delete_directory(directory);
   free(config);
   MCTF_FINISH();
}
