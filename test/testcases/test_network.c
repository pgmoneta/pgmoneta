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
#include <network.h>
#include <shmem.h>
#include <utils.h>
#include <mctf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

/**
 * The longest path that fits in sun_path must bind to that full path, and a
 * path that is one character longer must be rejected, not cut.
 */
MCTF_TEST(test_network_bind_unix_socket_path_boundary)
{
   int fd = -1;
   int cfd = -1;
   int ret;
   char base[MAX_PATH];
   char dir[MAX_PATH];
   char path[MAX_PATH];
   const char* file = ".s.pgmoneta";
   size_t max_total = sizeof(((struct sockaddr_un*)NULL)->sun_path) - 1;
   struct main_configuration* config = NULL;
   void* old_shmem = shmem;

   memset(base, 0, sizeof(base));
   memset(dir, 0, sizeof(dir));
   memset(path, 0, sizeof(path));

   config = (struct main_configuration*)calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "calloc for config should succeed");
   config->backlog = 5;
   shmem = config;

   pgmoneta_snprintf(base, sizeof(base), "%s/pgmoneta_sock_edge_XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base), cleanup, "mkdtemp should succeed");

   /* A directory whose path plus "/" plus the file name is max_total characters */
   pgmoneta_snprintf(dir, sizeof(dir), "%s/", base);
   MCTF_ASSERT(strlen(dir) + 1 < max_total - strlen(file), cleanup, "TMPDIR is too long for this test");
   memset(dir + strlen(dir), 'a', max_total - strlen(file) - 1 - strlen(dir));
   MCTF_ASSERT_INT_EQ(mkdir(dir, S_IRWXU), 0, cleanup, "mkdir should succeed");
   MCTF_ASSERT_INT_EQ((int)(strlen(dir) + 1 + strlen(file)), (int)max_total, cleanup, "path must be the longest that fits");

   ret = pgmoneta_bind_unix_socket(dir, (char*)file, &fd);
   MCTF_ASSERT_INT_EQ(ret, 0, cleanup, "Binding the longest path that fits should succeed");

   pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir, file);
   MCTF_ASSERT_INT_EQ(access(path, F_OK), 0, cleanup, "The socket must be at the full path, not a cut one");

   /* The client side must not cut either: one character more would reach this socket */
   MCTF_ASSERT_INT_EQ(pgmoneta_connect_unix_socket(dir, (char*)file, &cfd), 0, cleanup, "Connecting to the longest path that fits should succeed");
   close(cfd);
   cfd = -1;
   MCTF_ASSERT_INT_EQ(pgmoneta_connect_unix_socket(dir, ".s.pgmonetaX", &cfd), 1, cleanup, "Connecting to a path one character too long must fail, not reach a cut path");
   MCTF_ASSERT_INT_EQ(cfd, -1, cleanup, "fd should be -1 on failure");

   close(fd);
   fd = -1;
   unlink(path);
   MCTF_ASSERT_INT_EQ(rmdir(dir), 0, cleanup, "Directory should be empty");

   /* One character more must be rejected */
   pgmoneta_snprintf(dir, sizeof(dir), "%s/", base);
   memset(dir + strlen(dir), 'a', max_total - strlen(file) - strlen(dir));
   MCTF_ASSERT_INT_EQ(mkdir(dir, S_IRWXU), 0, cleanup, "mkdir should succeed");
   MCTF_ASSERT_INT_EQ((int)(strlen(dir) + 1 + strlen(file)), (int)max_total + 1, cleanup, "path must be one too long");

   ret = pgmoneta_bind_unix_socket(dir, (char*)file, &fd);
   MCTF_ASSERT(ret != 0, cleanup, "Binding a path one character too long should fail");

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   if (cfd >= 0)
   {
      close(cfd);
   }
   if (strlen(dir) > 0)
   {
      pgmoneta_snprintf(path, sizeof(path), "%s/%s", dir, file);
      path[max_total] = '\0';
      unlink(path);
      rmdir(dir);
   }
   if (strlen(base) > 0)
   {
      rmdir(base);
   }
   shmem = old_shmem;
   free(config);
   MCTF_FINISH();
}

/**
 * pgmoneta_bind_unix_socket must reject a socket path that doesn't fit
 * in sun_path instead of binding and chmod'ing truncated paths.
 */
MCTF_TEST(test_network_bind_unix_socket_path_too_long)
{
   int fd = -1;
   int ret;
   char base[MAX_PATH];
   char dir[MAX_PATH];
   char path[MAX_PATH];
   size_t lengths[] = {100, 106};
   struct stat st;
   struct sockaddr_un addr;
   struct main_configuration* config = NULL;
   void* old_shmem = shmem;

   memset(base, 0, sizeof(base));
   memset(dir, 0, sizeof(dir));

   config = (struct main_configuration*)calloc(1, sizeof(struct main_configuration));
   MCTF_ASSERT_PTR_NONNULL(config, cleanup, "calloc for config should succeed");
   config->backlog = 5;
   shmem = config;

   pgmoneta_snprintf(base, sizeof(base), "%s/pgmoneta_sock_long_XXXXXX", pgmoneta_get_tmpdir());
   MCTF_ASSERT_PTR_NONNULL(mkdtemp(base), cleanup, "mkdtemp should succeed");

   for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
   {
      /* A directory path of lengths[i] characters */
      pgmoneta_snprintf(dir, sizeof(dir), "%s/", base);
      MCTF_ASSERT(strlen(dir) < lengths[i], cleanup, "TMPDIR is too long for this test");
      memset(dir + strlen(dir), 'a', lengths[i] - strlen(dir));
      MCTF_ASSERT_INT_EQ(mkdir(dir, S_IRWXU), 0, cleanup, "mkdir should succeed");

      ret = pgmoneta_bind_unix_socket(dir, ".s.pgmoneta", &fd);
      MCTF_ASSERT(ret != 0, cleanup, "Binding a too long socket path should fail");

      MCTF_ASSERT_INT_EQ(stat(dir, &st), 0, cleanup, "stat on directory should succeed");
      MCTF_ASSERT_INT_EQ(st.st_mode & 0777, S_IRWXU, cleanup, "Directory permissions must not change");

      /* Nothing may be created in or next to the directory */
      MCTF_ASSERT_INT_EQ(rmdir(dir), 0, cleanup, "Directory should stay empty");
      MCTF_ASSERT_INT_EQ(rmdir(base), 0, cleanup, "Parent directory should stay empty");
      MCTF_ASSERT_INT_EQ(mkdir(base, S_IRWXU), 0, cleanup, "mkdir should succeed");
      memset(dir, 0, sizeof(dir));

      if (fd >= 0)
      {
         close(fd);
         fd = -1;
      }
   }

cleanup:
   if (fd >= 0)
   {
      close(fd);
   }
   if (strlen(dir) > 0)
   {
      /* Remove what a truncated bind may have left behind */
      chmod(dir, S_IRWXU);
      pgmoneta_snprintf(path, sizeof(path), "%s/.s.pgmoneta", dir);
      path[sizeof(addr.sun_path) - 1] = '\0';
      unlink(path);
      pgmoneta_snprintf(path, sizeof(path), "%s/.s.pgmoneta", dir);
      path[106] = '\0';
      unlink(path);
      rmdir(dir);
   }
   if (strlen(base) > 0)
   {
      rmdir(base);
   }
   shmem = old_shmem;
   free(config);
   MCTF_FINISH();
}
