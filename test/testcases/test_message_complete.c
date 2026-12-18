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
#include <info.h>
#include <memory.h>
#include <message.h>
#include <shmem.h>
#include <utils.h>
#include <mctf.h>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * Regression tests for the SCRAM split-message fix (pgagroal #834): an
 * AuthenticationSASLContinue split across multiple network segments was parsed
 * after the first read(), so sasl_continue->length - 9 underflowed (size_t)
 * and reached the SCRAM parsers with a huge value.
 *
 * pgmoneta_read_complete_message() must keep reading until the byte count
 * declared in the message header has arrived, and must reject a header whose
 * declared length is malformed.
 */

/* AuthenticationSASLContinue: 'R' + int32 length + int32 11 + SCRAM payload */
static ssize_t
build_sasl_continue(char* buffer, size_t size)
{
   const char* payload = "r=clientnonceservernonce,s=c2FsdA==,i=4096";
   size_t total = 1 + 4 + 4 + strlen(payload);

   if (size < total)
   {
      return -1;
   }

   pgmoneta_write_byte(buffer, 'R');
   pgmoneta_write_int32(buffer + 1, (int32_t)(total - 1));
   pgmoneta_write_int32(buffer + 5, 11);
   memcpy(buffer + 9, payload, strlen(payload));

   return (ssize_t)total;
}

/* Baseline: a message arriving in a single segment is returned as-is. */
MCTF_TEST(test_complete_message_single_segment)
{
   int sv[2] = {-1, -1};
   char buffer[128];
   ssize_t total;
   int status;
   struct message* msg = NULL;

   pgmoneta_memory_init();

   total = build_sasl_continue(buffer, sizeof(buffer));
   MCTF_ASSERT(total > 0, cleanup, "failed to build test message");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   MCTF_ASSERT(write(sv[1], buffer, total) == total, cleanup, "write failed");

   status = pgmoneta_read_complete_message(NULL, sv[0], &msg);

   MCTF_ASSERT_INT_EQ(status, MESSAGE_STATUS_OK, cleanup, "single segment should succeed");
   MCTF_ASSERT(msg != NULL, cleanup, "message should be returned");
   MCTF_ASSERT(msg->kind == 'R', cleanup, "kind should be R");
   MCTF_ASSERT_INT_EQ((int)msg->length, (int)total, cleanup, "length should match the declared length");

cleanup:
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

/* Split message must be assembled before parsing. */
MCTF_TEST(test_complete_message_split_segments)
{
   int sv[2] = {-1, -1};
   char buffer[128];
   ssize_t total;
   int status;
   pid_t pid = -1;
   struct message* msg = NULL;

   pgmoneta_memory_init();

   total = build_sasl_continue(buffer, sizeof(buffer));
   MCTF_ASSERT(total > 0, cleanup, "failed to build test message");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "fork failed");

   if (pid == 0)
   {
      /* writer: 3 bytes (shorter than the 5 byte header), pause, 4 more
       * bytes, pause, the rest -- forces partial reads on the reader */
      close(sv[0]);
      write(sv[1], buffer, 3);
      usleep(50 * 1000);
      write(sv[1], buffer + 3, 4);
      usleep(50 * 1000);
      write(sv[1], buffer + 7, total - 7);
      close(sv[1]);
      _exit(0);
   }

   close(sv[1]);
   sv[1] = -1;

   status = pgmoneta_read_complete_message(NULL, sv[0], &msg);

   MCTF_ASSERT_INT_EQ(status, MESSAGE_STATUS_OK, cleanup, "split message should be assembled");
   MCTF_ASSERT(msg != NULL, cleanup, "message should be returned");
   MCTF_ASSERT(msg->kind == 'R', cleanup, "kind should be R");
   MCTF_ASSERT_INT_EQ((int)msg->length, (int)total, cleanup, "all declared bytes should have been read");

cleanup:
   if (pid > 0)
   {
      waitpid(pid, NULL, 0);
   }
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

/* A peer that disappears mid-message is an error, not a partial message. */
MCTF_TEST(test_complete_message_truncated_by_close)
{
   int sv[2] = {-1, -1};
   char buffer[128];
   ssize_t total;
   int status;
   struct message* msg = NULL;

   pgmoneta_memory_init();

   total = build_sasl_continue(buffer, sizeof(buffer));
   MCTF_ASSERT(total > 0, cleanup, "failed to build test message");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   /* half the message, then close */
   MCTF_ASSERT(write(sv[1], buffer, total / 2) == total / 2, cleanup, "write failed");
   close(sv[1]);
   sv[1] = -1;

   status = pgmoneta_read_complete_message(NULL, sv[0], &msg);

   MCTF_ASSERT(status != MESSAGE_STATUS_OK, cleanup, "truncated message must not be returned as complete");
   MCTF_ASSERT(msg == NULL, cleanup, "no message should be returned");

cleanup:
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

/* A header whose declared length cannot be valid is rejected. Negative: the
 * rejection path deliberately logs an ERROR. */
MCTF_TEST_NEGATIVE(test_complete_message_invalid_declared_length)
{
   int sv[2] = {-1, -1};
   char buffer[8];
   int status;
   struct message* msg = NULL;

   pgmoneta_memory_init();

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   /* 'R' declaring a length of 3: less than the length field itself */
   pgmoneta_write_byte(buffer, 'R');
   pgmoneta_write_int32(buffer + 1, 3);

   MCTF_ASSERT(write(sv[1], buffer, 5) == 5, cleanup, "write failed");

   status = pgmoneta_read_complete_message(NULL, sv[0], &msg);

   MCTF_ASSERT_INT_EQ(status, MESSAGE_STATUS_ERROR, cleanup, "invalid declared length must be an error");
   MCTF_ASSERT(msg == NULL, cleanup, "no message should be returned");

cleanup:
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

/* A copy stream whose server closed the connection is an error, not "no data
 * yet". Negative: the closed connection deliberately logs an ERROR. */
MCTF_TEST_NEGATIVE(test_copy_stream_closed_by_server)
{
   int sv[2] = {-1, -1};
   struct stream_buffer* buffer = NULL;
   pid_t pid;
   int wstatus = 0;

   pgmoneta_memory_stream_buffer_init(&buffer);
   MCTF_ASSERT(buffer != NULL && buffer->buffer != NULL, cleanup, "stream buffer init failed");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   close(sv[1]);
   sv[1] = -1;

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "fork failed");

   if (pid == 0)
   {
      struct main_configuration* config = NULL;
      struct message msg;
      int status;

      alarm(5);

      /* private configuration so the shared one is left untouched */
      config = (struct main_configuration*)calloc(1, sizeof(struct main_configuration));
      if (config == NULL)
      {
         _exit(2);
      }
      if (shmem != NULL)
      {
         memcpy(config, shmem, sizeof(struct main_configuration));
      }
      config->running = true;
      config->common.servers[0].online = true;
      shmem = config;

      memset(&msg, 0, sizeof(msg));
      status = pgmoneta_consume_copy_stream_start(0, NULL, sv[0], buffer, &msg);

      _exit(status == MESSAGE_STATUS_ERROR ? 0 : 1);
   }

   MCTF_ASSERT(waitpid(pid, &wstatus, 0) == pid, cleanup, "waitpid failed");
   MCTF_ASSERT(!WIFSIGNALED(wstatus), cleanup, "kept reading after the server closed the connection");
   MCTF_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, cleanup, "closed connection not reported as an error");

cleanup:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   pgmoneta_memory_stream_buffer_free(buffer);
   MCTF_FINISH();
}

/* A copy stream message that ends exactly at the end of the buffered data
 * must be returned without waiting for more data. Runs in a child process
 * with a timeout, since the broken behaviour blocks forever. */
MCTF_TEST(test_copy_stream_message_ends_at_buffer_end)
{
   int sv[2] = {-1, -1};
   const char* payload = "copy data";
   size_t total = 1 + 4 + strlen(payload);
   struct stream_buffer* buffer = NULL;
   pid_t pid;
   int wstatus = 0;

   pgmoneta_memory_stream_buffer_init(&buffer);
   MCTF_ASSERT(buffer != NULL && buffer->buffer != NULL, cleanup, "stream buffer init failed");

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   pgmoneta_write_byte(buffer->buffer, 'd');
   pgmoneta_write_int32(buffer->buffer + 1, (int32_t)(4 + strlen(payload)));
   memcpy(buffer->buffer + 5, payload, strlen(payload));
   buffer->end = total;

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "fork failed");

   if (pid == 0)
   {
      struct main_configuration* config = NULL;
      struct message msg;
      int status;

      alarm(5);

      /* private configuration so the shared one is left untouched */
      config = (struct main_configuration*)calloc(1, sizeof(struct main_configuration));
      if (config == NULL)
      {
         _exit(2);
      }
      if (shmem != NULL)
      {
         memcpy(config, shmem, sizeof(struct main_configuration));
      }
      config->running = true;
      config->common.servers[0].online = true;
      shmem = config;

      memset(&msg, 0, sizeof(msg));
      status = pgmoneta_consume_copy_stream_start(0, NULL, sv[0], buffer, &msg);

      _exit(status == MESSAGE_STATUS_OK && msg.kind == 'd' && msg.length == (ssize_t)strlen(payload) ? 0 : 1);
   }

   MCTF_ASSERT(waitpid(pid, &wstatus, 0) == pid, cleanup, "waitpid failed");
   MCTF_ASSERT(!WIFSIGNALED(wstatus), cleanup, "blocked waiting for data after a complete message");
   MCTF_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, cleanup, "complete message not returned");

cleanup:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   pgmoneta_memory_stream_buffer_free(buffer);
   MCTF_FINISH();
}

/*
 * Run pgmoneta_consume_data_row_messages() in a child process with a private
 * configuration where pgmoneta is, or isn't, running and the server is, or
 * isn't, online. No message is sent, so a result set can only be incomplete.
 *
 * @return the exit status of the child: 0 if the call failed and left the
 * response alone, 1 if it reported success or returned a response
 */
static int
consume_data_rows_without_result(bool running, bool online)
{
   int sv[2] = {-1, -1};
   struct stream_buffer* buffer = NULL;
   pid_t pid;
   int wstatus = 0;
   int result = -1;

   pgmoneta_memory_stream_buffer_init(&buffer);
   if (buffer == NULL || buffer->buffer == NULL)
   {
      goto done;
   }

   if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
   {
      goto done;
   }

   pid = fork();
   if (pid < 0)
   {
      goto done;
   }

   if (pid == 0)
   {
      struct main_configuration* config = NULL;
      struct query_response* response = NULL;
      int status;

      alarm(5);

      /* private configuration so the shared one is left untouched */
      config = (struct main_configuration*)calloc(1, sizeof(struct main_configuration));
      if (config == NULL)
      {
         _exit(2);
      }
      if (shmem != NULL)
      {
         memcpy(config, shmem, sizeof(struct main_configuration));
      }
      config->running = running;
      config->common.servers[0].online = online;
      shmem = config;

      status = pgmoneta_consume_data_row_messages(0, NULL, sv[0], buffer, &response);

      _exit(status != 0 && response == NULL ? 0 : 1);
   }

   if (waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus))
   {
      result = WEXITSTATUS(wstatus);
   }

done:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   pgmoneta_memory_stream_buffer_free(buffer);

   return result;
}

/* When pgmoneta is shutting down the loop that reads the result set never runs.
 * That used to be reported as success with a NULL response, and the backup
 * worker then read response->tuples[0]. */
MCTF_TEST(test_data_row_messages_incomplete_when_shutting_down)
{
   MCTF_ASSERT_INT_EQ(consume_data_rows_without_result(false, true), 0, cleanup,
                      "an empty result set was reported as success while pgmoneta shuts down");

cleanup:
   MCTF_FINISH();
}

/* Same when the server was marked offline, e.g. by "mode offline" during a backup */
MCTF_TEST(test_data_row_messages_incomplete_when_server_offline)
{
   MCTF_ASSERT_INT_EQ(consume_data_rows_without_result(true, false), 0, cleanup,
                      "an empty result set was reported as success while the server is offline");

cleanup:
   MCTF_FINISH();
}

/*
 * Regression tests for the RowDescription heap overflow (issue #1904):
 * pgmoneta_query_execute() copied the column count and each column name
 * straight from the 'T' reply into struct query_response's fixed
 * names[MAX_NUMBER_OF_COLUMNS][MISC_LENGTH] (8 x 128) without a bound, so a
 * reply with more than 8 columns, or a name longer than 127 bytes, overran the
 * array and corrupted the heap. The parser must reject such a reply instead.
 */

/* Build a RowDescription ('T') with ncols fields, each name namelen bytes. */
static size_t
build_rowdescription(unsigned char* b, int ncols, int namelen)
{
   unsigned char* body = b + 5; /* after the kind byte and the int32 length */
   size_t o = 0;

   pgmoneta_write_int16(body + o, (int16_t)ncols);
   o += 2;
   for (int i = 0; i < ncols; i++)
   {
      memset(body + o, 'c', namelen);
      o += namelen;
      body[o++] = 0; /* name NUL terminator */
      pgmoneta_write_int32(body + o, 0);
      o += 4; /* table oid */
      pgmoneta_write_int16(body + o, 0);
      o += 2; /* column attribute number */
      pgmoneta_write_int32(body + o, 25);
      o += 4; /* type oid */
      pgmoneta_write_int16(body + o, -1);
      o += 2; /* type length */
      pgmoneta_write_int32(body + o, -1);
      o += 4; /* type modifier */
      pgmoneta_write_int16(body + o, 0);
      o += 2; /* format code */
   }

   b[0] = 'T';
   pgmoneta_write_int32(b + 1, (int32_t)(o + 4)); /* length covers itself + body */

   return 5 + o;
}

/* Build a ReadyForQuery ('Z') so pgmoneta_query_execute() stops reading. */
static size_t
build_ready(unsigned char* b)
{
   b[0] = 'Z';
   pgmoneta_write_int32(b + 1, 5);
   b[5] = 'I';

   return 6;
}

/*
 * Feed a crafted RowDescription + ReadyForQuery to pgmoneta_query_execute() in
 * a child process, so a heap overflow shows up as a killed child rather than
 * taking the test runner down. Returns the child exit status, or -1 when the
 * child was killed by a signal. 0 means the reply was rejected cleanly.
 */
static int
query_execute_rejects(int ncols, int namelen)
{
   int sv[2] = {-1, -1};
   unsigned char buf[8192];
   size_t n;
   pid_t pid;
   int wstatus = 0;
   int result = -1;

   if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
   {
      return -1;
   }

   n = build_rowdescription(buf, ncols, namelen);
   n += build_ready(buf + n);

   if (write(sv[1], buf, n) != (ssize_t)n)
   {
      goto done;
   }

   pid = fork();
   if (pid < 0)
   {
      goto done;
   }

   if (pid == 0)
   {
      void* mem = NULL;
      struct message* query = NULL;
      struct query_response* response = NULL;
      int status;

      alarm(5);

      pgmoneta_memory_init();
      if (pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &mem))
      {
         _exit(2);
      }
      if (pgmoneta_init_main_configuration(mem))
      {
         _exit(2);
      }
      shmem = mem;

      if (pgmoneta_create_query_message("SELECT 1", &query) != MESSAGE_STATUS_OK)
      {
         _exit(2);
      }

      status = pgmoneta_query_execute(NULL, sv[0], query, &response);

      _exit(status != 0 && response == NULL ? 0 : 1);
   }

   if (waitpid(pid, &wstatus, 0) == pid && WIFEXITED(wstatus))
   {
      result = WEXITSTATUS(wstatus);
   }
   /* A child killed by a signal (the overflow crashing) leaves result == -1. */

done:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }

   return result;
}

/* More than MAX_NUMBER_OF_COLUMNS columns must be rejected, not written past
 * names[MAX_NUMBER_OF_COLUMNS]. Negative: the rejection path logs an ERROR. */
MCTF_TEST_NEGATIVE(test_query_execute_rejects_too_many_columns)
{
   MCTF_ASSERT_INT_EQ(query_execute_rejects(9, 1), 0, cleanup,
                      "a RowDescription with 9 columns was not rejected cleanly");

cleanup:
   MCTF_FINISH();
}

/* A column name longer than MISC_LENGTH must be rejected, not memcpy'd into a
 * 128 byte names[i] slot. Negative: the rejection path logs an ERROR. */
MCTF_TEST_NEGATIVE(test_query_execute_rejects_long_column_name)
{
   MCTF_ASSERT_INT_EQ(query_execute_rejects(1, 2000), 0, cleanup,
                      "a RowDescription with a 2000 byte column name was not rejected cleanly");

cleanup:
   MCTF_FINISH();
}

/*
 * Regression tests for the pgmoneta_query_response_get_data() NULL dereference
 * and off-by-one column check (issue #1919). An empty result set leaves
 * response->tuples == NULL, which the function dereferenced; and the range
 * check let column == number_of_columns through, reading one slot past the row.
 */

/* RowDescription ('T') with one column named "c". */
static size_t
build_rowdescription_1col(unsigned char* b)
{
   unsigned char* body = b + 5;
   size_t o = 0;

   pgmoneta_write_int16(body + o, 1);
   o += 2;
   body[o++] = 'c';
   body[o++] = 0;
   pgmoneta_write_int32(body + o, 0);
   o += 4;
   pgmoneta_write_int16(body + o, 0);
   o += 2;
   pgmoneta_write_int32(body + o, 25);
   o += 4;
   pgmoneta_write_int16(body + o, -1);
   o += 2;
   pgmoneta_write_int32(body + o, -1);
   o += 4;
   pgmoneta_write_int16(body + o, 0);
   o += 2;

   b[0] = 'T';
   pgmoneta_write_int32(b + 1, (int32_t)(o + 4));

   return 5 + o;
}

/* CommandComplete ('C') with the tag "SELECT 0". */
static size_t
build_command_complete(unsigned char* b)
{
   const char* tag = "SELECT 0";
   size_t tag_len = strlen(tag) + 1;

   b[0] = 'C';
   pgmoneta_write_int32(b + 1, (int32_t)(4 + tag_len));
   memcpy(b + 5, tag, tag_len);

   return 5 + tag_len;
}

/* ReadyForQuery ('Z'). */
static size_t
build_ready_for_query(unsigned char* b)
{
   b[0] = 'Z';
   pgmoneta_write_int32(b + 1, 5);
   b[5] = 'I';

   return 6;
}

/*
 * An empty result set (RowDescription + CommandComplete, no DataRow) makes
 * pgmoneta_query_execute() return success with tuples == NULL. Reading it back
 * with pgmoneta_query_response_get_data() used to dereference the NULL tuples.
 * Run in a child so the crash does not take the test runner down. Negative: the
 * query path logs an ERROR.
 */
MCTF_TEST_NEGATIVE(test_query_response_get_data_no_rows)
{
   int sv[2] = {-1, -1};
   unsigned char buf[4096];
   size_t n;
   pid_t pid;
   int wstatus = 0;

   MCTF_ASSERT_INT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0, cleanup, "socketpair failed");

   n = build_rowdescription_1col(buf);
   n += build_command_complete(buf + n);
   n += build_ready_for_query(buf + n);
   MCTF_ASSERT(write(sv[1], buf, n) == (ssize_t)n, cleanup, "write failed");

   pid = fork();
   MCTF_ASSERT(pid >= 0, cleanup, "fork failed");

   if (pid == 0)
   {
      void* mem = NULL;
      struct message* query = NULL;
      struct query_response* response = NULL;

      alarm(5);

      pgmoneta_memory_init();
      if (pgmoneta_create_shared_memory(sizeof(struct main_configuration), HUGEPAGE_OFF, &mem))
      {
         _exit(2);
      }
      if (pgmoneta_init_main_configuration(mem))
      {
         _exit(2);
      }
      shmem = mem;

      if (pgmoneta_create_query_message("SELECT 1", &query) != MESSAGE_STATUS_OK)
      {
         _exit(2);
      }

      if (pgmoneta_query_execute(NULL, sv[0], query, &response))
      {
         _exit(3);
      }

      /* response has columns but no rows: get_data must return NULL, not crash */
      _exit(pgmoneta_query_response_get_data(response, 0) == NULL ? 0 : 1);
   }

   MCTF_ASSERT(waitpid(pid, &wstatus, 0) == pid, cleanup, "waitpid failed");
   MCTF_ASSERT(!WIFSIGNALED(wstatus), cleanup, "get_data crashed on an empty result set");
   MCTF_ASSERT(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, cleanup,
               "get_data did not return NULL on an empty result set");

cleanup:
   if (sv[0] >= 0)
   {
      close(sv[0]);
   }
   if (sv[1] >= 0)
   {
      close(sv[1]);
   }
   MCTF_FINISH();
}

/* A column index that is not 0..number_of_columns-1 must return NULL, not read
 * past the row. The data array is deliberately given an extra non-NULL slot, so
 * the old `column > number_of_columns` check would return that slot instead. */
MCTF_TEST(test_query_response_get_data_column_out_of_range)
{
   struct query_response response;
   struct tuple row;
   char* data[2];

   memset(&response, 0, sizeof(response));
   data[0] = (char*)"value";
   data[1] = (char*)"past-the-end";
   row.data = data;
   row.next = NULL;
   response.number_of_columns = 1;
   response.tuples = &row;

   MCTF_ASSERT_PTR_NONNULL(pgmoneta_query_response_get_data(&response, 0), cleanup,
                           "column 0 should be returned");
   MCTF_ASSERT(pgmoneta_query_response_get_data(&response, 1) == NULL, cleanup,
               "column == number_of_columns must be rejected");
   MCTF_ASSERT(pgmoneta_query_response_get_data(&response, -1) == NULL, cleanup,
               "a negative column must be rejected");

cleanup:
   MCTF_FINISH();
}

MCTF_TEST(test_message_malloc_alignment)
{
   struct message* msg = NULL;
   struct tuple* tpl = NULL;
   struct query_response* resp = NULL;
   struct stream_buffer* sbuf = NULL;
   struct backup* bkp = NULL;

   MCTF_ASSERT(_Alignof(struct message) <= _Alignof(max_align_t), cleanup,
               "struct message alignment exceeds max_align_t guaranteed by malloc()");
   MCTF_ASSERT(_Alignof(struct tuple) <= _Alignof(max_align_t), cleanup,
               "struct tuple alignment exceeds max_align_t guaranteed by malloc()");
   MCTF_ASSERT(_Alignof(struct query_response) <= _Alignof(max_align_t), cleanup,
               "struct query_response alignment exceeds max_align_t guaranteed by malloc()");
   MCTF_ASSERT(_Alignof(struct stream_buffer) <= _Alignof(max_align_t), cleanup,
               "struct stream_buffer alignment exceeds max_align_t guaranteed by malloc()");
   MCTF_ASSERT(_Alignof(struct backup) <= _Alignof(max_align_t), cleanup,
               "struct backup alignment exceeds max_align_t guaranteed by malloc()");

   msg = malloc(sizeof(struct message));
   MCTF_ASSERT_PTR_NONNULL(msg, cleanup, "malloc failed for struct message");
   MCTF_ASSERT((uintptr_t)msg % _Alignof(struct message) == 0, cleanup,
               "malloc() returned a pointer misaligned for struct message");

   tpl = malloc(sizeof(struct tuple));
   MCTF_ASSERT_PTR_NONNULL(tpl, cleanup, "malloc failed for struct tuple");
   MCTF_ASSERT((uintptr_t)tpl % _Alignof(struct tuple) == 0, cleanup,
               "malloc() returned a pointer misaligned for struct tuple");

   resp = malloc(sizeof(struct query_response));
   MCTF_ASSERT_PTR_NONNULL(resp, cleanup, "malloc failed for struct query_response");
   MCTF_ASSERT((uintptr_t)resp % _Alignof(struct query_response) == 0, cleanup,
               "malloc() returned a pointer misaligned for struct query_response");

   sbuf = malloc(sizeof(struct stream_buffer));
   MCTF_ASSERT_PTR_NONNULL(sbuf, cleanup, "malloc failed for struct stream_buffer");
   MCTF_ASSERT((uintptr_t)sbuf % _Alignof(struct stream_buffer) == 0, cleanup,
               "malloc() returned a pointer misaligned for struct stream_buffer");

   bkp = malloc(sizeof(struct backup));
   MCTF_ASSERT_PTR_NONNULL(bkp, cleanup, "malloc failed for struct backup");
   MCTF_ASSERT((uintptr_t)bkp % _Alignof(struct backup) == 0, cleanup,
               "malloc() returned a pointer misaligned for struct backup");

cleanup:
   free(bkp);
   free(sbuf);
   free(resp);
   free(tpl);
   free(msg);
   MCTF_FINISH();
}
