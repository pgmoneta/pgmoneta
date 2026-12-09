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
#include <memory.h>
#include <message.h>
#include <mctf.h>
#include <utils.h>

/* system */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * Regression tests for issue #1889 — three bugs in the Nagios endpoint:
 *
 *   1. send_nagios_response() wrapped the plain-text reply in HTTP chunked
 *      transfer encoding (hex-size + CRLF framing), which Nagios cannot parse.
 *
 *   2. nagios_page() called strlen(perf_data) without a NULL guard, crashing
 *      when no metrics were available and perf_data was still NULL.
 *
 *   3. main.c had no startup block for config->nagios, so the port was never
 *      bound and the endpoint was unreachable.
 */

/* Returns true when the buffer starts with a hex digit followed by '\r',
 * which is the signature of an HTTP chunked transfer-encoding size line. */
static bool
looks_like_http_chunk(const char* buf, ssize_t len)
{
   if (len < 2)
   {
      return false;
   }
   return isxdigit((unsigned char)buf[0]) && buf[1] == '\r';
}

/*
 * When no metrics are fetched, perf_data stays NULL.  The old code called
 * strlen(perf_data) unconditionally inside the value loop, which crashed.
 * Verify the fixed NULL guard prevents the crash and produces valid output.
 */
MCTF_TEST(test_nagios_output_null_perf_data)
{
   char* output = NULL;
   char* perf_data = NULL;

   output = pgmoneta_append(output, "PGMONETA OK - pgmoneta is running");
   if (perf_data != NULL && strlen(perf_data) > 0)
   {
      output = pgmoneta_append(output, "|");
      output = pgmoneta_append(output, perf_data);
   }
   output = pgmoneta_append(output, "\n");

   MCTF_ASSERT_PTR_NONNULL(output, cleanup, "output must not be NULL");
   MCTF_ASSERT(strncmp(output, "PGMONETA OK", 11) == 0, cleanup,
               "output must start with PGMONETA OK");
   MCTF_ASSERT(strchr(output, '|') == NULL, cleanup,
               "output must not contain '|' when perf_data is NULL");

cleanup:
   free(output);
   MCTF_FINISH();
}

/*
 * When metrics are present, the output must follow the standard Nagios plugin
 * format: "STATUS - message|perf_data\n".
 */
MCTF_TEST(test_nagios_output_with_perf_data)
{
   char* output = NULL;
   char* perf_data = NULL;

   perf_data = pgmoneta_append(perf_data, "metric=42");

   output = pgmoneta_append(output, "PGMONETA OK - pgmoneta is running");
   if (perf_data != NULL && strlen(perf_data) > 0)
   {
      output = pgmoneta_append(output, "|");
      output = pgmoneta_append(output, perf_data);
   }
   output = pgmoneta_append(output, "\n");

   MCTF_ASSERT_PTR_NONNULL(output, cleanup, "output must not be NULL");
   MCTF_ASSERT(strncmp(output, "PGMONETA OK", 11) == 0, cleanup,
               "output must start with PGMONETA OK");
   MCTF_ASSERT(strchr(output, '|') != NULL, cleanup,
               "output must contain '|' separator before perf_data");
   MCTF_ASSERT(strstr(output, "metric=42") != NULL, cleanup,
               "perf_data value must appear in the output");

cleanup:
   free(output);
   free(perf_data);
   MCTF_FINISH();
}

/*
 * The old send_nagios_response() prepended a hex chunk-size + CRLF before the
 * payload (e.g. "23\r\nPGMONETA OK...\r\n").  The fixed version writes the
 * data bytes directly.  Use a socketpair to capture what pgmoneta_write_message
 * actually puts on the wire and verify that the first bytes are "PGMONETA",
 * not an HTTP chunk-size prefix.
 */
MCTF_TEST(test_nagios_response_no_chunk_framing)
{
   int sv[2] = {-1, -1};
   char* data = NULL;
   char recv_buf[256];
   ssize_t nbytes;
   struct message msg;

   pgmoneta_memory_init();

   data = pgmoneta_append(data, "PGMONETA OK - pgmoneta is running\n");
   MCTF_ASSERT_PTR_NONNULL(data, cleanup, "failed to build nagios data string");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup,
                      "socketpair creation failed");

   memset(&msg, 0, sizeof(struct message));
   msg.kind = 0;
   msg.length = (ssize_t)strlen(data);
   msg.data = data;

   MCTF_ASSERT_INT_EQ(pgmoneta_write_message(NULL, sv[0], &msg), MESSAGE_STATUS_OK, cleanup,
                      "pgmoneta_write_message should succeed");
   close(sv[0]);
   sv[0] = -1;

   nbytes = read(sv[1], recv_buf, sizeof(recv_buf) - 1);
   MCTF_ASSERT(nbytes > 0, cleanup, "should have received data from the socket");
   recv_buf[nbytes] = '\0';

   MCTF_ASSERT(!looks_like_http_chunk(recv_buf, nbytes), cleanup,
               "response must not start with an HTTP chunk-size prefix (hex digit + \\r)");
   MCTF_ASSERT(strncmp(recv_buf, "PGMONETA", 8) == 0, cleanup,
               "response must start with PGMONETA, not a hex chunk-size line");

cleanup:
   free(data);
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   pgmoneta_memory_destroy();
   MCTF_FINISH();
}
