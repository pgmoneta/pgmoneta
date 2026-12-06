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
#include <mctf.h>
#include <prometheus.h>
#include <tscommon.h>
#include <utils.h>

#include <errno.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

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
