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
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED
 * TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
 * ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH
 * DAMAGE.
 */

/* pgmoneta */
#include <pgmoneta.h>
#include <mctf.h>
#include <network.h>
#include <tscommon.h>

/* system */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

/*
 * Integration tests for issue #1899 — three bugs in the Nagios endpoint:
 *
 *   1. send_nagios_response() wrapped the plain-text reply in HTTP chunked
 *      transfer encoding (hex-size + CRLF framing), which Nagios cannot parse.
 *
 *   2. nagios_page() called strlen(perf_data) without a NULL guard, crashing
 *      when no metrics were available and perf_data was still NULL.
 *
 *   3. main.c had no startup block for config->nagios, so the port was never
 *      bound and the endpoint was completely unreachable on a fresh start.
 *
 * All three are caught by test_nagios_endpoint_reply: it connects to the live
 * nagios port that must be bound at startup (catches bug 3), reads raw bytes
 * (catches bug 1 — a chunk-size prefix would make the check fail), and the
 * server must not crash before replying (catches bug 2).
 */

/*
 * Connect to the live nagios port, read the response, and verify:
 *   - The port is bound at startup (bug 3: was never bound before first reload)
 *   - The first bytes are "PGMONETA OK" not a hex chunk-size line (bug 1)
 *   - The server does not crash before replying (bug 2: NULL perf_data crash)
 */
MCTF_TEST(test_nagios_endpoint_reply)
{
   struct main_configuration* config;
   int fd = -1;
   char buf[65536];
   ssize_t nbytes;
   size_t total = 0;
   fd_set rfds;
   struct timeval tv;

   pgmoneta_test_setup();

   config = (struct main_configuration*)shmem;

   MCTF_ASSERT(config->nagios > 0, cleanup,
               "nagios port must be configured (set nagios = <port> in pgmoneta.conf)");

   MCTF_ASSERT_INT_EQ(pgmoneta_connect("localhost", config->nagios, &fd), 0, cleanup,
                      "could not connect to nagios port %d — port must be bound at startup",
                      config->nagios);

   FD_ZERO(&rfds);
   FD_SET(fd, &rfds);
   tv.tv_sec = 5;
   tv.tv_usec = 0;
   MCTF_ASSERT(select(fd + 1, &rfds, NULL, NULL, &tv) > 0, cleanup,
               "timed out waiting for nagios reply on port %d", config->nagios);

   nbytes = read(fd, buf, sizeof(buf) - 1);
   MCTF_ASSERT(nbytes > 0, cleanup, "no data received from nagios port");
   buf[nbytes] = '\0';

   total = (size_t)nbytes;

   while (strchr(buf, '\n') == NULL && total < sizeof(buf) - 1)
   {
      FD_ZERO(&rfds);
      FD_SET(fd, &rfds);

      tv.tv_sec = 5;
      tv.tv_usec = 0;

      MCTF_ASSERT(select(fd + 1, &rfds, NULL, NULL, &tv) > 0,
                  cleanup, "timed out waiting for remaining Nagios response");

      nbytes = read(fd, buf + total, sizeof(buf) - total - 1);

      if (nbytes == 0)
      {
         break;
      }

      MCTF_ASSERT(nbytes > 0, cleanup, "failed to read remaining Nagios response");

      total += (size_t)nbytes;
      buf[total] = '\0';
   }

   MCTF_ASSERT(strchr(buf, '\n') != NULL, cleanup,
               "incomplete Nagios response");

   MCTF_ASSERT(strchr(buf, '\n') != NULL, cleanup,
               "incomplete Nagios response");

   /* A chunk-size prefix looks like "2A\r\n..." — first byte is a hex digit */
   MCTF_ASSERT(!isxdigit((unsigned char)buf[0]) || buf[1] != '\r', cleanup,
               "response starts with an HTTP chunk-size prefix; expected plain text");

   MCTF_ASSERT(strncmp(buf, "PGMONETA OK", 11) == 0, cleanup,
               "expected response to start with 'PGMONETA OK', got: %.64s", buf);

   MCTF_ASSERT(strstr(buf, "pgmoneta_state=1") != NULL,
               cleanup, "metric without labels must keep its original name");

   MCTF_ASSERT(strstr(buf, "pgmoneta_version_version_") != NULL,
               cleanup, "metric label must be included");

   MCTF_ASSERT(strstr(buf, "pgmoneta_active_backup_name_primary=") != NULL,
               cleanup, "perfdata label must carry the server name");

   MCTF_ASSERT(strstr(buf, "pgmoneta_active_backup=") == NULL,
               cleanup, "perfdata must not contain the old unlabeled metric name");

   MCTF_ASSERT(strstr(buf, "pgmoneta_retention_server_name_primary_parameter_days=") != NULL,
               cleanup, "all Prometheus labels must be included in perfdata");

   MCTF_ASSERT(strstr(buf, "_endpoint_") == NULL,
               cleanup, "endpoint attribute must be excluded");

cleanup:
   if (fd >= 0)
   {
      pgmoneta_disconnect(fd);
   }
   pgmoneta_test_teardown();
   MCTF_FINISH();
}
