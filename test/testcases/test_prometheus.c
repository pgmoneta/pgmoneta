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
#include <art.h>
#include <deque.h>
#include <mctf.h>
#include <prometheus.h>
#include <prometheus_client.h>
#include <tscommon.h>
#include <utils.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

struct mock_metrics_server
{
   int listen_fd;
   const char* body;
};

static void*
mock_metrics_server_thread(void* arg)
{
   struct mock_metrics_server* srv = (struct mock_metrics_server*)arg;
   int client_fd = -1;
   char req_buf[1024];
   char header[256];
   size_t body_len = 0;
   size_t req_len = 0;

   client_fd = accept(srv->listen_fd, NULL, NULL);
   if (client_fd < 0)
   {
      return NULL;
   }

   while (req_len < sizeof(req_buf) - 1)
   {
      ssize_t n = recv(client_fd, req_buf + req_len, sizeof(req_buf) - 1 - req_len, 0);
      if (n <= 0)
      {
         break;
      }
      req_len += (size_t)n;
      req_buf[req_len] = '\0';
      if (strstr(req_buf, "\r\n\r\n") != NULL)
      {
         break;
      }
   }

   body_len = strlen(srv->body);
   pgmoneta_snprintf(header, sizeof(header),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: text/plain; version=0.0.4\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     body_len);

   send(client_fd, header, strlen(header), 0);
   send(client_fd, srv->body, body_len, 0);

   close(client_fd);
   return NULL;
}

MCTF_TEST(test_prometheus_plain_redirect_unterminated_buffer)
{
   struct main_configuration* config = NULL;
   pgmoneta_time_t saved_timeout = {0};
   char saved_host[MISC_LENGTH];
   int saved_metrics = 0;
   bool have_saved_config = false;
   SSL_CTX* ctx = NULL;
   SSL* ssl = NULL;
   int sockets[2] = {-1, -1};
   pid_t pid = -1;
   char* payload = NULL;
   char resp[512];
   size_t total_written = 0;
   int status = 0;
   void (*saved_sigpipe)(int) = SIG_ERR;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shmem config is NULL");
   saved_timeout = config->authentication_timeout;
   memcpy(saved_host, config->host, sizeof(saved_host));
   saved_metrics = config->metrics;
   have_saved_config = true;

   config->authentication_timeout = PGMONETA_TIME_SEC(5);
   pgmoneta_snprintf(config->host, sizeof(config->host), "localhost");
   config->metrics = 5001;

   ctx = SSL_CTX_new(TLS_server_method());
   MCTF_ASSERT_PTR_NONNULL(ctx, cleanup, "failed to create SSL_CTX");
   ssl = SSL_new(ctx);
   MCTF_ASSERT_PTR_NONNULL(ssl, cleanup, "failed to create SSL");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0, cleanup, "socketpair failed");

   {
      int sockbuf = DEFAULT_BUFFER_SIZE * 2;
      MCTF_ASSERT_INT_EQ(setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf)), 0, cleanup, "setsockopt SO_SNDBUF failed");
      MCTF_ASSERT_INT_EQ(setsockopt(sockets[1], SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf)), 0, cleanup, "setsockopt SO_RCVBUF failed");
   }

   payload = malloc(DEFAULT_BUFFER_SIZE);
   MCTF_ASSERT_PTR_NONNULL(payload, cleanup, "failed to allocate payload");
   memset(payload, 'A', DEFAULT_BUFFER_SIZE);

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "fork failed");

   if (pid == 0)
   {
      close(sockets[0]);
      free(payload);
      pgmoneta_prometheus(ssl, sockets[1]);
      _exit(1);
   }

   close(sockets[1]);
   sockets[1] = -1;

   saved_sigpipe = signal(SIGPIPE, SIG_IGN);

   while (total_written < DEFAULT_BUFFER_SIZE)
   {
      ssize_t n = write(sockets[0], payload + total_written, DEFAULT_BUFFER_SIZE - total_written);
      if (n < 0)
      {
         if (errno == EINTR)
         {
            continue;
         }
         if (errno == EPIPE)
         {
            break;
         }
         MCTF_ASSERT(false, cleanup, "write to socketpair failed");
      }
      if (n == 0)
      {
         break;
      }
      total_written += (size_t)n;
   }
   if (saved_sigpipe != SIG_ERR)
   {
      signal(SIGPIPE, saved_sigpipe);
      saved_sigpipe = SIG_ERR;
   }
   shutdown(sockets[0], SHUT_WR);

   while (read(sockets[0], resp, sizeof(resp)) > 0)
   {
   }
   close(sockets[0]);
   sockets[0] = -1;

   MCTF_ASSERT(waitpid(pid, &status, 0) == pid, cleanup, "waitpid failed");
   pid = -1;
   MCTF_ASSERT(WIFEXITED(status), cleanup, "child did not exit normally");
   MCTF_ASSERT_INT_EQ(WEXITSTATUS(status), 0, cleanup, "child exited with non-zero status");

cleanup:
   if (saved_sigpipe != SIG_ERR)
   {
      signal(SIGPIPE, saved_sigpipe);
   }
   if (have_saved_config && config != NULL)
   {
      config->authentication_timeout = saved_timeout;
      memcpy(config->host, saved_host, sizeof(config->host));
      config->metrics = saved_metrics;
   }
   if (pid > 0)
   {
      waitpid(pid, &status, 0);
   }
   if (sockets[0] >= 0)
   {
      close(sockets[0]);
   }
   if (sockets[1] >= 0)
   {
      close(sockets[1]);
   }
   free(payload);
   if (ssl != NULL)
   {
      SSL_free(ssl);
   }
   if (ctx != NULL)
   {
      SSL_CTX_free(ctx);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}

MCTF_TEST(test_prometheus_client_subset_labels)
{
   struct main_configuration* config = NULL;
   char saved_host[MISC_LENGTH];
   int saved_metrics = 0;
   char saved_cert[MAX_PATH];
   char saved_key[MAX_PATH];
   bool have_saved_config = false;
   int listen_fd = -1;
   struct sockaddr_in addr;
   socklen_t addr_len = sizeof(addr);
   pthread_t thread;
   bool thread_started = false;
   struct mock_metrics_server srv;
   struct prometheus_bridge* bridge = NULL;
   struct prometheus_metric* metric = NULL;
   struct deque_iterator* iter = NULL;
   const char* values[3] = {"10", "20", "30"};
   uint32_t expected_attrs[3] = {3, 2, 1};
   int idx = 0;
   const char* body =
      "# HELP test_metric A test metric\n"
      "# TYPE test_metric gauge\n"
      "test_metric{server=\"primary\",db=\"app\"} 10\n"
      "test_metric{server=\"primary\"} 20\n"
      "test_metric 30\n";

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "shmem config is NULL");

   memcpy(saved_host, config->host, sizeof(saved_host));
   saved_metrics = config->metrics;
   memcpy(saved_cert, config->metrics_cert_file, sizeof(saved_cert));
   memcpy(saved_key, config->metrics_key_file, sizeof(saved_key));
   have_saved_config = true;

   listen_fd = socket(AF_INET, SOCK_STREAM, 0);
   MCTF_ASSERT(listen_fd >= 0, cleanup, "socket failed");

   memset(&addr, 0, sizeof(addr));
   addr.sin_family = AF_INET;
   addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   addr.sin_port = 0;

   MCTF_ASSERT_INT_EQ(bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)), 0, cleanup, "bind failed");
   MCTF_ASSERT_INT_EQ(listen(listen_fd, 1), 0, cleanup, "listen failed");
   MCTF_ASSERT_INT_EQ(getsockname(listen_fd, (struct sockaddr*)&addr, &addr_len), 0, cleanup, "getsockname failed");

   pgmoneta_snprintf(config->host, sizeof(config->host), "127.0.0.1");
   config->metrics = ntohs(addr.sin_port);
   config->metrics_cert_file[0] = '\0';
   config->metrics_key_file[0] = '\0';

   srv.listen_fd = listen_fd;
   srv.body = body;
   MCTF_ASSERT_INT_EQ(pthread_create(&thread, NULL, mock_metrics_server_thread, &srv), 0, cleanup, "pthread_create failed");
   thread_started = true;

   MCTF_ASSERT_INT_EQ(pgmoneta_prometheus_client_create_bridge(&bridge), 0, cleanup, "create bridge failed");
   MCTF_ASSERT_INT_EQ(pgmoneta_prometheus_client_get(config->metrics, bridge), 0, cleanup, "prometheus client get failed");

   pthread_join(thread, NULL);
   thread_started = false;

   metric = (struct prometheus_metric*)pgmoneta_art_search(bridge->metrics, (char*)"test_metric");
   MCTF_ASSERT_PTR_NONNULL(metric, cleanup, "test_metric not found in bridge");
   MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(metric->definitions), 3, cleanup, "expected 3 distinct label definitions");

   MCTF_ASSERT_INT_EQ(pgmoneta_deque_iterator_create(metric->definitions, &iter), 0, cleanup, "iterator create failed");
   while (pgmoneta_deque_iterator_next(iter))
   {
      struct prometheus_attributes* attrs = (struct prometheus_attributes*)iter->value->data;
      struct prometheus_value* val = NULL;

      MCTF_ASSERT(idx < 3, cleanup, "unexpected extra definition");
      MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(attrs->attributes), (int)expected_attrs[idx], cleanup, "unexpected attribute count");
      MCTF_ASSERT_INT_EQ((int)pgmoneta_deque_size(attrs->values), 1, cleanup, "expected 1 value per definition");

      val = (struct prometheus_value*)pgmoneta_deque_peek(attrs->values, NULL);
      MCTF_ASSERT_PTR_NONNULL(val, cleanup, "missing value");
      MCTF_ASSERT(pgmoneta_compare_string(val->value, (char*)values[idx]), cleanup, "unexpected sample value");
      idx++;
   }

cleanup:
   pgmoneta_deque_iterator_destroy(iter);
   if (thread_started)
   {
      if (listen_fd >= 0)
      {
         shutdown(listen_fd, SHUT_RDWR);
      }
      pthread_join(thread, NULL);
   }
   if (listen_fd >= 0)
   {
      close(listen_fd);
   }
   pgmoneta_prometheus_client_destroy_bridge(bridge);
   if (have_saved_config && config != NULL)
   {
      memcpy(config->host, saved_host, sizeof(config->host));
      config->metrics = saved_metrics;
      memcpy(config->metrics_cert_file, saved_cert, sizeof(config->metrics_cert_file));
      memcpy(config->metrics_key_file, saved_key, sizeof(config->metrics_key_file));
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
